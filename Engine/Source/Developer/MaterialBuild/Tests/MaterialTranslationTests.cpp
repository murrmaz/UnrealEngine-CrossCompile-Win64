// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Material translation without Engine: the dispatcher translates a graph of MaterialBuild's expressions with the MIR
// translator, the legacy translator reports that it is missing unless an engine host provides it, and the default
// Substrate and texture kind translators stand in for Engine's. TranslateMaterial translates a material for its shader map id.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "CoreGlobals.h"
#include "HAL/IConsoleManager.h"
#include "MaterialBuildTestEngineHost.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/MaterialInsights.h"
#include "Materials/MaterialShaderMapKey.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Materials/Translation/MaterialTranslatorDDC.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "MIR/MIRTypes.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringBuilder.h"
#include "RHIGlobals.h"
#include "RHIShaderPlatform.h"
#include "StaticParameterSet.h"
#include "Templates/UnrealTemplate.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

namespace UE::MaterialBuild::Tests
{

template<typename T>
static T* AddMaterialExpression(UMaterial& Material)
{
	T* Expression = NewObject<T>(&Material, NAME_None, RF_Transient);
	Expression->Material = &Material;
	Material.GetEditorOnlyData()->ExpressionCollection.AddExpression(Expression);
	return Expression;
}

template<typename T>
static T* AddFunctionExpression(UMaterialFunction& Function)
{
	T* Expression = NewObject<T>(&Function, NAME_None, RF_Transient);
	Expression->Function = &Function;
	Function.GetEditorOnlyData()->ExpressionCollection.AddExpression(Expression);
	return Expression;
}

// The result of translating a material through the dispatcher.
struct FDispatchedTranslation
{
	bool bSucceeded = false;
	TArray<FString> Errors;
	// The generated Material.ush, empty when the translation failed.
	FString MaterialSource;

	bool HasError(const TCHAR* Text) const
	{
		return Errors.ContainsByPredicate([Text](const FString& Error) { return Error.Contains(Text, ESearchCase::CaseSensitive); });
	}
};

// Translates Material for SM6 at high quality through MaterialTranslation::TranslateMaterialToHLSL, without the
// translation DDC, with the MIR translator or the legacy one.
static FDispatchedTranslation TranslateThroughDispatcher(UMaterial& Material, bool bUseMIR, bool bForceLegacyCompatibilityValidation = false)
{
	Material.UpdateCachedExpressionData();

	FMaterialResource Resource;
	Resource.SetMaterial(&Material, nullptr, SP_PCD3D_SM6, EMaterialQualityLevel::High);

	FStaticParameterSet StaticParameters;
	Resource.GetStaticParameterSet(StaticParameters);

	FMaterialShaderMapId ShaderMapId;
	Resource.BuildShaderMapId(ShaderMapId, nullptr);
	ShaderMapId.bUsingNewHLSLGenerator = bUseMIR;

	FDispatchedTranslation Result;
	FTranslateMaterialParams Params;
	Params.Material = &Resource;
	Params.FeatureLevel = ERHIFeatureLevel::SM6;
	Params.QualityLevel = EMaterialQualityLevel::High;
	Params.StaticParameters = &StaticParameters;
	Params.ShaderMapId = &ShaderMapId;
	Params.OutCompileErrors = &Result.Errors;
	Params.bForceDisableTranslationDDC = true;
	Params.bForceLegacyCompatibilityValidation = bForceLegacyCompatibilityValidation;

	FMaterialCompilationOutput CompilationOutput;
	TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
	Result.bSucceeded = MaterialTranslation::TranslateMaterialToHLSL(Params, CompilationOutput, MaterialEnvironment) == MaterialTranslation::EMaterialTranslationResult::Succeeded;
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
	return Result;
}

// Installs the default Substrate and texture kind translators for the scope, putting back the installed ones after. When
// none was installed, the getter returned the default, and null is put back so the default is not seen as installed.
struct FDefaultTranslatorsScope
{
	const MaterialTranslation::ISubstrateTranslator* PreviousSubstrate = &MaterialTranslation::GetSubstrateTranslator();
	const MaterialTranslation::ITextureKindTranslator* PreviousTextureKind = &MaterialTranslation::GetTextureKindTranslator();

	FDefaultTranslatorsScope()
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

	~FDefaultTranslatorsScope()
	{
		MaterialTranslation::SetSubstrateTranslator(PreviousSubstrate);
		MaterialTranslation::SetTextureKindTranslator(PreviousTextureKind);
	}
};

TEST_CASE("MaterialBuild::Translation::A graph of MaterialBuild expressions translates without Engine", "[MaterialBuild][Translation]")
{
	FDefaultTranslatorsScope DefaultTranslators;

	// MF_Scale: Out = In * Factor, Factor a constant.
	TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), TEXT("MF_Scale"), RF_Transient));
	UMaterialExpressionFunctionInput* In = AddFunctionExpression<UMaterialExpressionFunctionInput>(*Function);
	In->InputName = TEXT("In");
	In->InputType = FunctionInput_Vector3;
	In->ConditionallyGenerateId(true);
	UMaterialExpressionConstant* Factor = AddFunctionExpression<UMaterialExpressionConstant>(*Function);
	Factor->R = 2.0f;
	UMaterialExpressionMultiply* Scale = AddFunctionExpression<UMaterialExpressionMultiply>(*Function);
	Scale->A.Connect(0, In);
	Scale->B.Connect(0, Factor);
	UMaterialExpressionFunctionOutput* Out = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
	Out->OutputName = TEXT("Out");
	Out->A.Connect(0, Scale);
	Out->ConditionallyGenerateId(true);

	// Scaled = MF_Scale(float3 constant, through a reroute), declared by a named reroute. BaseColor = Scaled, read from the
	// declaration, EmissiveColor = Scaled * Tint, read through a usage of it, Roughness = a scalar parameter.
	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionConstant3Vector* Color = AddMaterialExpression<UMaterialExpressionConstant3Vector>(*Material);
	Color->Constant = FLinearColor(0.25f, 0.5f, 0.75f);
	UMaterialExpressionReroute* Reroute = AddMaterialExpression<UMaterialExpressionReroute>(*Material);
	Reroute->Input.Connect(0, Color);
	UMaterialExpressionMaterialFunctionCall* Call = AddMaterialExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
	REQUIRE(Call->SetMaterialFunction(Function.Get()));
	REQUIRE(Call->FunctionInputs.Num() == 1);
	Call->FunctionInputs[0].Input.Connect(0, Reroute);
	UMaterialExpressionNamedRerouteDeclaration* Declaration = AddMaterialExpression<UMaterialExpressionNamedRerouteDeclaration>(*Material);
	Declaration->Name = TEXT("Scaled");
	Declaration->Input.Connect(0, Call);
	UMaterialExpressionNamedRerouteUsage* Usage = AddMaterialExpression<UMaterialExpressionNamedRerouteUsage>(*Material);
	Usage->Declaration = Declaration;
	Usage->DeclarationGuid = Declaration->VariableGuid;
	UMaterialExpressionVectorParameter* Tint = AddMaterialExpression<UMaterialExpressionVectorParameter>(*Material);
	Tint->ParameterName = TEXT("Tint");
	Tint->DefaultValue = FLinearColor(0.5f, 0.5f, 0.5f, 1.0f);
	UMaterialExpressionMultiply* Tinted = AddMaterialExpression<UMaterialExpressionMultiply>(*Material);
	Tinted->A.Connect(0, Usage);
	Tinted->B.Connect(0, Tint);
	UMaterialExpressionScalarParameter* Roughness = AddMaterialExpression<UMaterialExpressionScalarParameter>(*Material);
	Roughness->ParameterName = TEXT("Rough");
	Roughness->DefaultValue = 0.25f;
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Declaration);
	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Tinted);
	Material->GetEditorOnlyData()->Roughness.Connect(0, Roughness);

	const FDispatchedTranslation Translation = TranslateThroughDispatcher(*Material, true);
	INFO(FString::Join(Translation.Errors, TEXT(" | ")));
	REQUIRE(Translation.bSucceeded);
	REQUIRE(!Translation.MaterialSource.IsEmpty());

	// BaseColor folds to the constant times the function's factor, 2. Scaled * Tint and the roughness parameter are uniform,
	// so the preshader computes them and the shader reads them from the uniform buffer; EmissiveColor lerps toward the
	// editor selection color. The other attributes keep their defaults.
	const TCHAR* ExpectedInputs =
		TEXT("PixelMaterialInputs.AmbientOcclusion = 1.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Anisotropy = 0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.BaseColor = float3(0.50000000f, 1.0000000f, 1.5000000f);\n")
		TEXT("\tPixelMaterialInputs.CustomData0 = 1.0000000f;\n")
		TEXT("\tPixelMaterialInputs.CustomData1 = 0.10000000f;\n")
		TEXT("\tPixelMaterialInputs.Displacement = -1.0000000f;\n")
		TEXT("\t\n")
		TEXT("\tfloat3 _0 = __Material_UB__.PreshaderBuffer[0].xyz;\n")
		TEXT("\tfloat3 _1 = (float3)__Material_UB__.PreshaderBuffer[0].w;\n")
		TEXT("\tMaterialFloat3 _2 = lerp(__Material_UB__.PreshaderBuffer[1].xyz, _0, _1);\n")
		TEXT("\tPixelMaterialInputs.EmissiveColor = _2;\n")
		TEXT("\tPixelMaterialInputs.Metallic = 0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Opacity = 1.0000000f;\n")
		TEXT("\tPixelMaterialInputs.OpacityMask = 1.0000000f;\n")
		TEXT("\tPixelMaterialInputs.PixelDepthOffset = 0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Refraction = (float3)0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Roughness = __Material_UB__.PreshaderBuffer[1].w;\n")
		TEXT("\tPixelMaterialInputs.ShadingModel = 1;\n")
		TEXT("\tPixelMaterialInputs.Specular = 0.50000000f;\n")
		TEXT("\tPixelMaterialInputs.Subsurface = (float4)0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Tangent = float3(1.0000000f, 0.0000000f, 0.0000000f);\n");
	INFO(Translation.MaterialSource.Mid(FMath::Max(0, Translation.MaterialSource.Find(TEXT("PixelMaterialInputs.AmbientOcclusion"))), 2000));
	CHECK(Translation.MaterialSource.Contains(ExpectedInputs, ESearchCase::CaseSensitive));
}

TEST_CASE("MaterialBuild::Translation::Without Engine the legacy translator reports that it is missing", "[MaterialBuild][Translation]")
{
	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionConstant3Vector* Color = AddMaterialExpression<UMaterialExpressionConstant3Vector>(*Material);
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Color);

	const FDispatchedTranslation Translation = TranslateThroughDispatcher(*Material, false);
	CHECK_FALSE(Translation.bSucceeded);
	CHECK(Translation.MaterialSource.IsEmpty());
	CHECK(Translation.HasError(TEXT("The legacy material translator is not available")));
}

TEST_CASE("MaterialBuild::Translation::The dispatcher hands legacy translation to the engine host", "[MaterialBuild][Translation]")
{
	FDefaultTranslatorsScope DefaultTranslators;
	FRecordingHost Recording;
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	Material->GetEditorOnlyData()->BaseColor.Connect(0, AddMaterialExpression<UMaterialExpressionConstant3Vector>(*Material));

	SECTION("A legacy material is translated by the host, and its result is the dispatcher's")
	{
		const FDispatchedTranslation Accepted = TranslateThroughDispatcher(*Material, false);
		CHECK(Accepted.bSucceeded);
		CHECK(Recording.NumLegacyTranslations == 1);
		CHECK_FALSE(Recording.bLastLegacyUsedNewHLSLGenerator);

		Recording.bLegacyTranslationSucceeds = false;
		const FDispatchedTranslation Rejected = TranslateThroughDispatcher(*Material, false);
		CHECK_FALSE(Rejected.bSucceeded);
		CHECK(Recording.NumLegacyTranslations == 2);
	}

	SECTION("The legacy compatibility pass asks the host first, and a rejection stops the MIR translation")
	{
		// Mode 0 turns the pass off; mode 1 runs it when validation forces it.
		IConsoleVariable* EnforceVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.Translator.EnforceLegacySupport"));
		REQUIRE(EnforceVariable);
		const int32 PreviousEnforce = EnforceVariable->GetInt();
		EnforceVariable->Set(1, ECVF_SetByCode);
		ON_SCOPE_EXIT { EnforceVariable->Set(PreviousEnforce, ECVF_SetByCode); };

		// The pass translates a copy of the id with the new generator flag cleared, so it is a real legacy translation.
		const FDispatchedTranslation Accepted = TranslateThroughDispatcher(*Material, true, true);
		INFO(FString::Join(Accepted.Errors, TEXT(" | ")));
		CHECK(Accepted.bSucceeded);
		CHECK_FALSE(Accepted.MaterialSource.IsEmpty());
		CHECK(Recording.NumLegacyTranslations == 1);
		CHECK_FALSE(Recording.bLastLegacyUsedNewHLSLGenerator);

		Recording.bLegacyTranslationSucceeds = false;
		const FDispatchedTranslation Rejected = TranslateThroughDispatcher(*Material, true, true);
		CHECK_FALSE(Rejected.bSucceeded);
		CHECK(Rejected.MaterialSource.IsEmpty());
		CHECK(Recording.NumLegacyTranslations == 2);
	}
}

TEST_CASE("MaterialBuild::Translation::Translations with the default translators have their own DDC keys", "[MaterialBuild][Translation]")
{
	FDefaultTranslatorsScope DefaultTranslators;

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	Material->GetEditorOnlyData()->BaseColor.Connect(0, AddMaterialExpression<UMaterialExpressionConstant3Vector>(*Material));
	Material->UpdateCachedExpressionData();

	FMaterialResource Resource;
	Resource.SetMaterial(Material.Get(), nullptr, SP_PCD3D_SM6, EMaterialQualityLevel::High);
	FMaterialShaderMapId ShaderMapId;
	Resource.BuildShaderMapId(ShaderMapId, nullptr);
	ShaderMapId.bUsingNewHLSLGenerator = true;

	// The key with the installed translators is the shader map key, the MIR suffix and the MIR translation version.
	TUtf8StringBuilder<2048> InstalledKey;
	InstalledKey << GetMaterialShaderMapKeyString(ShaderMapId, FConservativeShaderParameters(&Resource), SP_PCD3D_SM6, false);
	InstalledKey << UTF8TEXTVIEW("_MIR_");
	GMaterialIRTranslationDDCVersion.AppendString(InstalledKey, EGuidFormats::Digits);
	TUtf8StringBuilder<2048> DefaultKey;
	DefaultKey << InstalledKey << UTF8TEXTVIEW("_DefaultTranslators");

	const FIoHash Key = MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(Resource, ShaderMapId);
	CHECK(Key == FIoHash::HashBuffer(MakeMemoryView(DefaultKey)));
	CHECK(Key != FIoHash::HashBuffer(MakeMemoryView(InstalledKey)));
}

TEST_CASE("MaterialBuild::Translation::A bulk recompile caches the leading owners first, then begins and finishes every owner once", "[MaterialBuild][Translation]")
{
	// With the translation prefetch on, the owners after the leading one are all begun before any of them finishes; with it
	// off, every owner is begun and finished in turn. Either way the leading owner is complete before any other begins.
	TArray<FString> Calls;
	MaterialTranslation::CacheMaterialsForBulkRecompile(3, 1,
		[&Calls](int32 OwnerIndex) { Calls.Add(FString::Printf(TEXT("Begin%d"), OwnerIndex)); },
		[&Calls](int32 OwnerIndex) { Calls.Add(FString::Printf(TEXT("Finish%d"), OwnerIndex)); });

	INFO(FString::Join(Calls, TEXT(" ")));
	REQUIRE(Calls.Num() == 6);
	CHECK(Calls[0] == TEXT("Begin0"));
	CHECK(Calls[1] == TEXT("Finish0"));
	for (int32 OwnerIndex = 1; OwnerIndex < 3; ++OwnerIndex)
	{
		const int32 BeginAt = Calls.IndexOfByKey(FString::Printf(TEXT("Begin%d"), OwnerIndex));
		const int32 FinishAt = Calls.IndexOfByKey(FString::Printf(TEXT("Finish%d"), OwnerIndex));
		CHECK(BeginAt != INDEX_NONE);
		CHECK(FinishAt > BeginAt);
	}
}

TEST_CASE("MaterialBuild::Translation::Without a Substrate translator an aggregate holding Substrate data is reported", "[MaterialBuild][Translation]")
{
	FDefaultTranslatorsScope DefaultTranslators;

	// AG_Slab {Float3 Color, SubstrateData Slab}, passed through a function whose input is left unconnected, so the input
	// declares the aggregate from its defaults.
	TStrongObjectPtr<UMaterialAggregate> Aggregate(NewObject<UMaterialAggregate>(GetTransientPackage(), TEXT("AG_Slab"), RF_Transient));
	FMaterialAggregateAttribute& Color = Aggregate->Attributes.AddDefaulted_GetRef();
	Color.Name = TEXT("Color");
	Color.Type = EMaterialAggregateAttributeType::Float3;
	FMaterialAggregateAttribute& Slab = Aggregate->Attributes.AddDefaulted_GetRef();
	Slab.Name = TEXT("Slab");
	Slab.Type = EMaterialAggregateAttributeType::SubstrateData;

	TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), TEXT("MF_AggregatePassThrough"), RF_Transient));
	UMaterialExpressionFunctionInput* In = AddFunctionExpression<UMaterialExpressionFunctionInput>(*Function);
	In->InputName = TEXT("Data");
	In->InputType = FunctionInput_Aggregate;
	In->InputAggregate = Aggregate.Get();
	In->ConditionallyGenerateId(true);
	UMaterialExpressionFunctionOutput* Out = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
	Out->OutputName = TEXT("Result");
	Out->OutputAggregate = Aggregate.Get();
	Out->A.Connect(0, In);
	Out->ConditionallyGenerateId(true);

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionMaterialFunctionCall* Call = AddMaterialExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
	REQUIRE(Call->SetMaterialFunction(Function.Get()));
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Call);

	// Needs Substrate disabled: with it enabled, the missing translator is reported before any aggregate is declared.
	const IConsoleVariable* SubstrateVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Substrate"));
	REQUIRE(SubstrateVariable);
	REQUIRE(SubstrateVariable->GetInt() == 0);
	const FDispatchedTranslation Translation = TranslateThroughDispatcher(*Material, true);
	INFO(FString::Join(Translation.Errors, TEXT(" | ")));
	CHECK_FALSE(Translation.bSucceeded);
	CHECK(Translation.Errors.ContainsByPredicate([](const FString& Error)
	{
		return Error.Contains(TEXT("'Slab' holds Substrate data")) && Error.Contains(TEXT("no Substrate translator is installed"));
	}));
}

TEST_CASE("MaterialBuild::Translation::The default translators stand in for Engine's", "[MaterialBuild][Translation]")
{
	FDefaultTranslatorsScope DefaultTranslators;

	// A Substrate function input with nothing connected takes the default slab, which needs the Substrate translator. The
	// call feeds BaseColor: this process runs with Substrate disabled, so the translation never reads FrontMaterial.
	TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), TEXT("MF_Slab"), RF_Transient));
	UMaterialExpressionFunctionInput* In = AddFunctionExpression<UMaterialExpressionFunctionInput>(*Function);
	In->InputName = TEXT("Slab");
	In->InputType = FunctionInput_Substrate;
	In->ConditionallyGenerateId(true);
	UMaterialExpressionFunctionOutput* Out = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
	Out->OutputName = TEXT("Out");
	Out->A.Connect(0, In);
	Out->ConditionallyGenerateId(true);

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionMaterialFunctionCall* Call = AddMaterialExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
	REQUIRE(Call->SetMaterialFunction(Function.Get()));
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Call);

	// With Substrate disabled, only the default slab can report that the Substrate translator is missing.
	IConsoleVariable* SubstrateVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Substrate"));
	REQUIRE(SubstrateVariable);
	REQUIRE(SubstrateVariable->GetInt() == 0);
	const FDispatchedTranslation Translation = TranslateThroughDispatcher(*Material, true);
	INFO(FString::Join(Translation.Errors, TEXT(" | ")));
	CHECK_FALSE(Translation.bSucceeded);
	CHECK(Translation.HasError(TEXT("Substrate is not available: no Substrate translator is installed.")));

	// With Substrate enabled, every material needs the Substrate translator, as MaterialAttributes holds the Substrate
	// data: the translation reports that it is missing instead of building the aggregate without it.
	{
		const int32 PreviousSubstrate = SubstrateVariable->GetInt();
		SubstrateVariable->Set(1, ECVF_SetByCode);
		ON_SCOPE_EXIT { SubstrateVariable->Set(PreviousSubstrate, ECVF_SetByCode); };
		REQUIRE(SubstrateVariable->GetInt() == 1);

		TStrongObjectPtr<UMaterial> PlainMaterial(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		PlainMaterial->GetEditorOnlyData()->BaseColor.Connect(0, AddMaterialExpression<UMaterialExpressionConstant3Vector>(*PlainMaterial));
		const FDispatchedTranslation SubstrateTranslation = TranslateThroughDispatcher(*PlainMaterial, true);
		INFO(FString::Join(SubstrateTranslation.Errors, TEXT(" | ")));
		CHECK_FALSE(SubstrateTranslation.bSucceeded);
		CHECK(SubstrateTranslation.HasError(TEXT("Substrate is not available: no Substrate translator is installed.")));
	}

	// The default texture kind translator knows no texture kinds.
	const MaterialTranslation::ITextureKindTranslator& TextureKinds = MaterialTranslation::GetTextureKindTranslator();
	CHECK(TextureKinds.GetType(MCT_TextureVirtual).IsPoison());
	CHECK(TextureKinds.GetType(MCT_TextureCollection).IsPoison());
	CHECK_FALSE(TextureKinds.IsTexture(MIR::FType::MakeTexture2D()));
	CHECK_FALSE(TextureKinds.IsCollection(MIR::FType::MakeTexture2D()));
	CHECK(TextureKinds.GetMaterialValueType(MIR::FType::MakeTexture2D()) == MCT_Unknown);
	CHECK(TextureKinds.GetMaterialValueType(static_cast<const UObject*>(Material.Get())) == MCT_Unknown);
}

// A material resource kept out of the translation DDC, so every translation runs the translator.
class FTranslatedMaterialResource : public FMaterialResource
{
public:
	bool bCaptureInsightsOnAnyPlatform = false;

	virtual bool IsPersistent() const override { return false; }
	virtual bool ShouldCaptureMaterialInsightsOnAnyPlatform() const override { return bCaptureInsightsOnAnyPlatform; }
};

TEST_CASE("MaterialBuild::Translation::TranslateMaterial translates a material for its shader map id without Engine", "[MaterialBuild][Translation]")
{
	FDefaultTranslatorsScope DefaultTranslators;

	// BaseColor = a constant, Roughness = a scalar parameter.
	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	Material->GetEditorOnlyData()->BaseColor.Connect(0, AddMaterialExpression<UMaterialExpressionConstant3Vector>(*Material));
	UMaterialExpressionScalarParameter* Roughness = AddMaterialExpression<UMaterialExpressionScalarParameter>(*Material);
	Roughness->ParameterName = TEXT("Rough");
	Roughness->DefaultValue = 0.25f;
	Material->GetEditorOnlyData()->Roughness.Connect(0, Roughness);
	Material->UpdateCachedExpressionData();

	FTranslatedMaterialResource Resource;
	Resource.SetMaterial(Material.Get(), nullptr, SP_PCD3D_SM6, EMaterialQualityLevel::High);
	FStaticParameterSet StaticParameters;
	Resource.GetStaticParameterSet(StaticParameters);
	FMaterialShaderMapId ShaderMapId;
	Resource.BuildShaderMapId(ShaderMapId, nullptr);

	// Every active feature level's shader platform is DisplayedPlatform for the scope: the editor displays only that platform.
	EShaderPlatform SavedPlatforms[ERHIFeatureLevel::Num];
	for (int32 FeatureLevel = 0; FeatureLevel < ERHIFeatureLevel::Num; ++FeatureLevel)
	{
		SavedPlatforms[FeatureLevel] = GShaderPlatformForFeatureLevel[FeatureLevel];
	}
	ON_SCOPE_EXIT
	{
		for (int32 FeatureLevel = 0; FeatureLevel < ERHIFeatureLevel::Num; ++FeatureLevel)
		{
			GShaderPlatformForFeatureLevel[FeatureLevel] = SavedPlatforms[FeatureLevel];
		}
	};
	auto DisplayOnly = [](EShaderPlatform DisplayedPlatform)
	{
		for (int32 FeatureLevel = 0; FeatureLevel < ERHIFeatureLevel::Num; ++FeatureLevel)
		{
			GShaderPlatformForFeatureLevel[FeatureLevel] = DisplayedPlatform;
		}
	};

	FMaterialCompilationOutput CompilationOutput;
	TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;

	// Catches TranslateMaterial not running the translator, or dropping the shader map id, the static parameters or the
	// compilation output: the MIR translation must produce Material.ush with the parameter read from the uniform buffer.
	SECTION("A MIR material translates, and its parameter is in the uniform buffer")
	{
		ShaderMapId.bUsingNewHLSLGenerator = true;
		DisplayOnly(SP_PCD3D_SM6);
		const bool bSucceeded = MaterialTranslation::TranslateMaterial(Resource, ShaderMapId, StaticParameters, nullptr, CompilationOutput, MaterialEnvironment);
		INFO(FString::Join(Resource.GetCompileErrors(), TEXT(" | ")));
		REQUIRE(bSucceeded);
		CHECK(Resource.GetCompileErrors().IsEmpty());
		REQUIRE(MaterialEnvironment.IsValid());
		const FString* Source = MaterialEnvironment->IncludeVirtualPathToContentsMap.Find(TEXT("/Engine/Generated/Material.ush"));
		REQUIRE(Source);
		CHECK(Source->Contains(TEXT("PixelMaterialInputs.Roughness = __Material_UB__.PreshaderBuffer"), ESearchCase::CaseSensitive));
		// The MIR translator lays the uniforms out in the uniform table, the Rough parameter among them.
		REQUIRE(CompilationOutput.UsesUniformTable());
		CHECK(CompilationOutput.UniformTable.NumPrimitiveFloat4s > 0);
		const FHashedMaterialParameterInfo RoughInfo(FMaterialParameterInfo(Roughness->ParameterName));
		bool bHasRoughParameter = false;
		for (const FMaterialNumericParameterInfo& Parameter : CompilationOutput.UniformTable.NumericParameters)
		{
			bHasRoughParameter |= Parameter.ParameterInfo == RoughInfo;
		}
		CHECK(bHasRoughParameter);
	}

	// Catches errors no longer reaching the material: the MIR translator reports only through the params, so TranslateMaterial
	// must point them at the material's own compile errors and error expressions. Without a Substrate translator, a Substrate
	// function input left unconnected fails on its default slab.
	SECTION("A failed MIR translation reports to the material's compile errors and error expressions")
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), TEXT("MF_Slab"), RF_Transient));
		UMaterialExpressionFunctionInput* In = AddFunctionExpression<UMaterialExpressionFunctionInput>(*Function);
		In->InputName = TEXT("Slab");
		In->InputType = FunctionInput_Substrate;
		In->ConditionallyGenerateId(true);
		UMaterialExpressionFunctionOutput* Out = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Out->OutputName = TEXT("Out");
		Out->A.Connect(0, In);
		Out->ConditionallyGenerateId(true);

		TStrongObjectPtr<UMaterial> BrokenMaterial(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		UMaterialExpressionMaterialFunctionCall* Call = AddMaterialExpression<UMaterialExpressionMaterialFunctionCall>(*BrokenMaterial);
		REQUIRE(Call->SetMaterialFunction(Function.Get()));
		BrokenMaterial->GetEditorOnlyData()->BaseColor.Connect(0, Call);
		BrokenMaterial->UpdateCachedExpressionData();

		FTranslatedMaterialResource BrokenResource;
		BrokenResource.SetMaterial(BrokenMaterial.Get(), nullptr, SP_PCD3D_SM6, EMaterialQualityLevel::High);
		FStaticParameterSet BrokenStaticParameters;
		BrokenResource.GetStaticParameterSet(BrokenStaticParameters);
		FMaterialShaderMapId BrokenShaderMapId;
		BrokenResource.BuildShaderMapId(BrokenShaderMapId, nullptr);
		BrokenShaderMapId.bUsingNewHLSLGenerator = true;

		CHECK_FALSE(MaterialTranslation::TranslateMaterial(BrokenResource, BrokenShaderMapId, BrokenStaticParameters, nullptr, CompilationOutput, MaterialEnvironment));
		INFO(FString::Join(BrokenResource.GetCompileErrors(), TEXT(" | ")));
		CHECK(BrokenResource.GetCompileErrors().ContainsByPredicate([](const FString& Error)
		{
			return Error.Contains(TEXT("no Substrate translator is installed"), ESearchCase::CaseSensitive);
		}));
		CHECK_FALSE(BrokenResource.GetErrorExpressions().IsEmpty());
	}

	// Catches the insights gate: insights are captured for a shader platform the editor displays and replaced by each such
	// translation; not for other platforms unless the material asks for any platform; and never in a cook.
	SECTION("Insights are captured only for displayed platforms or when the material asks, and never in a cook")
	{
		ShaderMapId.bUsingNewHLSLGenerator = true;

		DisplayOnly(SP_VULKAN_SM5);
		REQUIRE(MaterialTranslation::TranslateMaterial(Resource, ShaderMapId, StaticParameters, nullptr, CompilationOutput, MaterialEnvironment));
		CHECK(Resource.GetMaterialInsights() == nullptr);

		DisplayOnly(SP_PCD3D_SM6);
		REQUIRE(MaterialTranslation::TranslateMaterial(Resource, ShaderMapId, StaticParameters, nullptr, CompilationOutput, MaterialEnvironment));
		const FMaterialInsights* FirstInsights = Resource.GetMaterialInsights();
		REQUIRE(FirstInsights != nullptr);
		// The translation fills the captured insights: the Rough parameter's place in the preshader buffer is recorded.
		CHECK(FirstInsights->UniformParameterAllocationInsights.ContainsByPredicate([](const FMaterialInsights::FUniformParameterAllocationInsight& Allocation)
		{
			return Allocation.ParameterName == TEXT("Rough");
		}));
		REQUIRE(MaterialTranslation::TranslateMaterial(Resource, ShaderMapId, StaticParameters, nullptr, CompilationOutput, MaterialEnvironment));
		CHECK(Resource.GetMaterialInsights() != nullptr);
		CHECK(Resource.GetMaterialInsights() != FirstInsights);

		FTranslatedMaterialResource AnyPlatformResource;
		AnyPlatformResource.bCaptureInsightsOnAnyPlatform = true;
		AnyPlatformResource.SetMaterial(Material.Get(), nullptr, SP_PCD3D_SM6, EMaterialQualityLevel::High);
		DisplayOnly(SP_VULKAN_SM5);
		REQUIRE(MaterialTranslation::TranslateMaterial(AnyPlatformResource, ShaderMapId, StaticParameters, nullptr, CompilationOutput, MaterialEnvironment));
		CHECK(AnyPlatformResource.GetMaterialInsights() != nullptr);

		FTranslatedMaterialResource CookResource;
		CookResource.bCaptureInsightsOnAnyPlatform = true;
		CookResource.SetMaterial(Material.Get(), nullptr, SP_PCD3D_SM6, EMaterialQualityLevel::High);
		TGuardValue<bool> Cooking(PRIVATE_GIsRunningCookCommandlet, true);
		REQUIRE(MaterialTranslation::TranslateMaterial(CookResource, ShaderMapId, StaticParameters, nullptr, CompilationOutput, MaterialEnvironment));
		CHECK(CookResource.GetMaterialInsights() == nullptr);
	}
}

} // namespace UE::MaterialBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
