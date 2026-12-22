// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "RHIShaderPlatform.h"
#include "StaticParameterSet.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

// Helpers of the MaterialBuild tests that translate a graph of MaterialBuild's own expressions to HLSL without Engine, through
// the dispatcher the engine calls.
namespace UE::MaterialBuild::Tests::Translation
{

// A material kept alive by the test.
inline TStrongObjectPtr<UMaterial> NewMaterial()
{
	return TStrongObjectPtr<UMaterial>(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
}

// A material function kept alive by the test.
inline TStrongObjectPtr<UMaterialFunction> NewFunction(const TCHAR* Name)
{
	return TStrongObjectPtr<UMaterialFunction>(NewObject<UMaterialFunction>(GetTransientPackage(), Name, RF_Transient));
}

template<typename ExpressionType>
ExpressionType* AddExpression(UMaterial& Material)
{
	ExpressionType* Expression = NewObject<ExpressionType>(&Material, NAME_None, RF_Transient);
	Expression->Material = &Material;
	Material.GetEditorOnlyData()->ExpressionCollection.AddExpression(Expression);
	return Expression;
}

template<typename ExpressionType>
ExpressionType* AddExpression(UMaterialFunction& Function)
{
	ExpressionType* Expression = NewObject<ExpressionType>(&Function, NAME_None, RF_Transient);
	Expression->Function = &Function;
	Function.GetEditorOnlyData()->ExpressionCollection.AddExpression(Expression);
	return Expression;
}

// The result of translating a material.
struct FTranslation
{
	bool bSucceeded = false;
	TArray<FString> Errors;
	// The generated Material.ush, empty when the translation failed.
	FString MaterialSource;
	// The parameters the material exposes to its instances, with their default values. The generated HLSL reads them by slot.
	FMaterialUniformTable UniformTable;
	// Whether the material runs a pixel discard of its own, which the shader compile must know.
	bool bUsesCustomHLSLPixelDiscard = false;

	bool HasError(const TCHAR* Text) const
	{
		return Errors.ContainsByPredicate([Text](const FString& Error) { return Error.Contains(Text, ESearchCase::CaseSensitive); });
	}

	FString AllErrors() const
	{
		return FString::Join(Errors, TEXT(" | "));
	}

	// The expression a pixel material input is assigned, such as "float3(0.5f, 1.0f, 1.5f)" for "BaseColor". Empty if the
	// input is not assigned.
	FString GetPixelInput(const TCHAR* Name) const
	{
		const FString Prefix = FString::Printf(TEXT("PixelMaterialInputs.%s = "), Name);
		int32 Start = MaterialSource.Find(Prefix, ESearchCase::CaseSensitive);
		if (Start == INDEX_NONE)
		{
			return FString();
		}
		Start += Prefix.Len();
		const int32 End = MaterialSource.Find(TEXT(";"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start);
		return End == INDEX_NONE ? FString() : MaterialSource.Mid(Start, End - Start);
	}
};

// Translates the material for SM6 at high quality through MaterialTranslation::TranslateMaterialToHLSL, without the
// translation DDC, with the MIR translator. A translation that generated no Material.ush counts as failed.
inline FTranslation Translate(UMaterial& Material)
{
	Material.UpdateCachedExpressionData();

	FMaterialResource Resource;
	Resource.SetMaterial(&Material, nullptr, SP_PCD3D_SM6, EMaterialQualityLevel::High);

	FStaticParameterSet StaticParameters;
	Resource.GetStaticParameterSet(StaticParameters);

	FMaterialShaderMapId ShaderMapId;
	Resource.BuildShaderMapId(ShaderMapId, nullptr);
	ShaderMapId.bUsingNewHLSLGenerator = true;

	FTranslation Result;
	FTranslateMaterialParams Params;
	Params.Material = &Resource;
	Params.FeatureLevel = ERHIFeatureLevel::SM6;
	Params.QualityLevel = EMaterialQualityLevel::High;
	Params.StaticParameters = &StaticParameters;
	Params.ShaderMapId = &ShaderMapId;
	Params.OutCompileErrors = &Result.Errors;
	Params.bForceDisableTranslationDDC = true;

	FMaterialCompilationOutput CompilationOutput;
	TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
	Result.bSucceeded = MaterialTranslation::TranslateMaterialToHLSL(Params, CompilationOutput, MaterialEnvironment) == MaterialTranslation::EMaterialTranslationResult::Succeeded;
	Result.UniformTable = CompilationOutput.UniformTable;
	Result.bUsesCustomHLSLPixelDiscard = CompilationOutput.bUsesCustomHLSLPixelDiscard;
	for (const FString& Error : Resource.GetCompileErrors())
	{
		Result.Errors.AddUnique(Error);
	}
	if (Result.bSucceeded && MaterialEnvironment.IsValid())
	{
		if (const FString* Source = MaterialEnvironment->IncludeVirtualPathToContentsMap.Find(TEXT("/Engine/Generated/Material.ush")))
		{
			Result.MaterialSource = *Source;
		}
	}
	// A translation that produced no source did not succeed, so tests comparing sources never compare two empty strings
	if (Result.MaterialSource.IsEmpty())
	{
		Result.bSucceeded = false;
	}
	return Result;
}

// Installs the default Substrate and texture kind translators for the scope, which are the ones a process without Engine has,
// and puts back the installed ones after. When none was installed, the getter returned the default, and null is put back so the
// default is not seen as installed.
struct FDefaultTranslatorsGuard
{
	const MaterialTranslation::ISubstrateTranslator* PreviousSubstrate = &MaterialTranslation::GetSubstrateTranslator();
	const MaterialTranslation::ITextureKindTranslator* PreviousTextureKind = &MaterialTranslation::GetTextureKindTranslator();

	FDefaultTranslatorsGuard()
	{
		MaterialTranslation::SetSubstrateTranslator(nullptr);
		MaterialTranslation::SetTextureKindTranslator(nullptr);
		if (PreviousSubstrate == &MaterialTranslation::GetSubstrateTranslator())
		{
			PreviousSubstrate = nullptr;
		}
		if (PreviousTextureKind == &MaterialTranslation::GetTextureKindTranslator())
		{
			PreviousTextureKind = nullptr;
		}
	}

	~FDefaultTranslatorsGuard()
	{
		MaterialTranslation::SetSubstrateTranslator(PreviousSubstrate);
		MaterialTranslation::SetTextureKindTranslator(PreviousTextureKind);
	}

	UE_NONCOPYABLE(FDefaultTranslatorsGuard);
};

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
