// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialBuildData.h"
#include "Math/UnrealMathUtility.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialExpressionAggregate.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialLayerSignature.h"
#include "Materials/MaterialLayersFunctions.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Misc/App.h"
#include "Misc/CString.h"
#include "Misc/Optional.h"
#include "RHIShaderPlatform.h"
#include "ShaderCompilerCore.h"
#include "StaticParameterSet.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

namespace MaterialLayerStackTests
{
	/** Output pins of a Break Material Attributes node. */
	constexpr int32 BreakOutputMetallic = 1;
	constexpr int32 BreakOutputRoughness = 3;

	/** Attribute defaults, read back when nothing in the stack writes the attribute. */
	constexpr float DefaultMetallic = 0.0f;
	constexpr float DefaultSpecular = 0.5f;
	constexpr float DefaultAnisotropy = 0.0f;

	/**
	 * Returns true when a transient material translates with the new translator alone. From mode 2 up,
	 * r.Material.Translator.EnforceLegacySupport translates every material with the legacy translator first.
	 */
	static bool IsNewTranslatorAvailable()
	{
		const IConsoleVariable* EnforceLegacySupport = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.Translator.EnforceLegacySupport"));
		return !EnforceLegacySupport || EnforceLegacySupport->GetInt() < 2;
	}

	template <typename ExpressionType>
	static ExpressionType* AddFunctionExpression(UMaterialFunction& InOutFunction)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&InOutFunction);
		InOutFunction.GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Function = &InOutFunction;
		return Expression;
	}

	/** A material layer whose only written attribute is Roughness, the value that identifies the layer in the translated source. */
	static TStrongObjectPtr<UMaterialFunction> CreateLayer(float InRoughness)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
		Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);

		UMaterialExpressionConstant* Roughness = AddFunctionExpression<UMaterialExpressionConstant>(*Function);
		Roughness->R = InRoughness;

		UMaterialExpressionMakeMaterialAttributes* Make = AddFunctionExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
		Make->Roughness.Connect(0, Roughness);

		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, Make);
		Output->ConditionallyGenerateId(true);

		return Function;
	}

	static UMaterialExpressionBreakMaterialAttributes* AddBlendInput(UMaterialFunction& InOutFunction, FName InName, EBlendInputRelevance InRelevance, int32 InSortPriority)
	{
		UMaterialExpressionFunctionInput* Input = AddFunctionExpression<UMaterialExpressionFunctionInput>(InOutFunction);
		Input->InputName = InName;
		Input->InputType = FunctionInput_MaterialAttributes;
		Input->BlendInputRelevance = InRelevance;
		Input->SortPriority = InSortPriority;
		Input->ConditionallyGenerateId(true);

		UMaterialExpressionBreakMaterialAttributes* Break = AddFunctionExpression<UMaterialExpressionBreakMaterialAttributes>(InOutFunction);
		Break->MaterialAttributes.Connect(0, Input);
		return Break;
	}

	/**
	 * A layer blend that records what it was given, so the translated source tells how the stack was wired:
	 *   Roughness  = Top.Roughness, the layer blended on top.
	 *   Metallic   = Bottom.Roughness, the layer or blend directly below.
	 *   Anisotropy = Bottom.Metallic, what the blend below had below it.
	 *   Specular   = InBlendId, the blend itself.
	 */
	static TStrongObjectPtr<UMaterialFunction> CreateBlend(float InBlendId)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
		Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);

		UMaterialExpressionBreakMaterialAttributes* Bottom = AddBlendInput(*Function, TEXT("Bottom"), EBlendInputRelevance::Bottom, 0);
		UMaterialExpressionBreakMaterialAttributes* Top = AddBlendInput(*Function, TEXT("Top"), EBlendInputRelevance::Top, 1);

		UMaterialExpressionConstant* BlendId = AddFunctionExpression<UMaterialExpressionConstant>(*Function);
		BlendId->R = InBlendId;

		UMaterialExpressionMakeMaterialAttributes* Make = AddFunctionExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
		Make->Roughness.Connect(BreakOutputRoughness, Top);
		Make->Metallic.Connect(BreakOutputRoughness, Bottom);
		Make->Anisotropy.Connect(BreakOutputMetallic, Bottom);
		Make->Specular.Connect(0, BlendId);

		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, Make);
		Output->ConditionallyGenerateId(true);

		return Function;
	}

	/** Builds a stack of InLayers, where InBlends[N] blends InLayers[N + 1] over what is below it. Null entries are kept. */
	static FMaterialLayersFunctions MakeStack(TConstArrayView<UMaterialFunctionInterface*> InLayers, TConstArrayView<UMaterialFunctionInterface*> InBlends)
	{
		check(InLayers.Num() > 0 && InBlends.Num() == InLayers.Num() - 1);

		FMaterialLayersFunctions Stack;
		Stack.AddDefaultBackgroundLayer();
		for (int32 LayerIndex = 1; LayerIndex < InLayers.Num(); ++LayerIndex)
		{
			Stack.AppendBlendedLayer();
		}

		for (int32 LayerIndex = 0; LayerIndex < InLayers.Num(); ++LayerIndex)
		{
			Stack.Layers[LayerIndex] = InLayers[LayerIndex];
		}
		for (int32 BlendIndex = 0; BlendIndex < InBlends.Num(); ++BlendIndex)
		{
			Stack.Blends[BlendIndex] = InBlends[BlendIndex];
		}
		return Stack;
	}

	template <typename ExpressionType>
	static ExpressionType* AddMaterialExpression(UMaterial& InOutMaterial)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&InOutMaterial);
		InOutMaterial.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Material = &InOutMaterial;
		return Expression;
	}

	/** Makes InOutMake a Make Aggregate of InAggregate whose first attribute is InValue. Output 0 is the aggregate. */
	static void InitMakeFirstAttribute(UMaterialExpressionAggregate& InOutMake, UMaterialAggregate* InAggregate, UMaterialExpression* InValue)
	{
		InOutMake.Kind = EMaterialExpressionMakeAggregateKind::UserDefined;
		InOutMake.UserAggregate = InAggregate;
		InOutMake.AttributeNames.Add(InAggregate->Attributes[0].Name);
		FMaterialExpressionAggregateEntry& Entry = InOutMake.Entries.AddDefaulted_GetRef();
		Entry.AttributeIndex = 0;
		Entry.Input.Connect(0, InValue);
		InOutMake.Outputs.SetNum(2);
	}

	/** Makes InOutBreak read the first attribute of InAggregate out of InSource. Output 1 is the attribute. */
	static void InitBreakFirstAttribute(UMaterialExpressionAggregate& InOutBreak, UMaterialAggregate* InAggregate, UMaterialExpression* InSource)
	{
		InOutBreak.Kind = EMaterialExpressionMakeAggregateKind::UserDefined;
		InOutBreak.UserAggregate = InAggregate;
		InOutBreak.PrototypeInput.Connect(0, InSource);
		InOutBreak.AttributeNames.Add(InAggregate->Attributes[0].Name);
		InOutBreak.Entries.AddDefaulted_GetRef().AttributeIndex = 0;
		InOutBreak.Outputs.SetNum(2);
	}

	/** Settings applied to the layers node before its graph is built. */
	struct FLayersNodeSettings
	{
		UMaterialAggregate* PayloadAggregate = nullptr;
		UMaterialAggregate* ReadOnlyAggregate = nullptr;
		/** When set, the ReadOnly pin is connected to a Make Aggregate node of this aggregate, whatever ReadOnlyAggregate is. */
		UMaterialAggregate* ReadOnlyConnection = nullptr;
		/** When set, the Make Aggregate on the ReadOnly pin assigns this value to the first attribute. */
		TOptional<float> ReadOnlyValue;
		/** When set, the Input pin is connected to a Make Material Attributes node assigning this Metallic. */
		TOptional<float> InputMetallic;
		/** When set, the Input pin is connected to a Make Aggregate node of PayloadAggregate assigning this value to the first attribute. */
		TOptional<float> InputPayloadValue;
		/** When true, the first attribute of PayloadAggregate is read out of the node output into Roughness, in place of the MaterialAttributes output. */
		bool bUnpackPayloadIntoRoughness = false;
	};

	/** Creates a transient material, forced onto the new or the legacy translator, whose attributes come from InStack. */
	static TStrongObjectPtr<UMaterial> CreateLayeredMaterial(FMaterialLayersFunctions const& InStack, bool bInUseNewTranslator, FLayersNodeSettings const& InSettings = FLayersNodeSettings())
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = bInUseNewTranslator ? EMaterialTranslatorProfile::Compatibility : EMaterialTranslatorProfile::Legacy;
		Material->bUseMaterialAttributes = !InSettings.bUnpackPayloadIntoRoughness;

		UMaterialExpressionMaterialAttributeLayers* Layers = NewObject<UMaterialExpressionMaterialAttributeLayers>(Material.Get());
		Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Layers);
		Layers->Material = Material.Get();
		Layers->DefaultLayers = InStack;
		Layers->PayloadAggregate = InSettings.PayloadAggregate;
		Layers->ReadOnlyAggregate = InSettings.ReadOnlyAggregate;

		if (InSettings.ReadOnlyConnection)
		{
			UMaterialExpressionAggregate* MakeReadOnly = AddMaterialExpression<UMaterialExpressionAggregate>(*Material);
			MakeReadOnly->Kind = EMaterialExpressionMakeAggregateKind::UserDefined;
			MakeReadOnly->UserAggregate = InSettings.ReadOnlyConnection;
			if (InSettings.ReadOnlyValue.IsSet())
			{
				UMaterialExpressionConstant* Value = AddMaterialExpression<UMaterialExpressionConstant>(*Material);
				Value->R = InSettings.ReadOnlyValue.GetValue();
				InitMakeFirstAttribute(*MakeReadOnly, InSettings.ReadOnlyConnection, Value);
			}
			Layers->ReadOnly.Connect(0, MakeReadOnly);
		}

		if (InSettings.InputMetallic.IsSet())
		{
			UMaterialExpressionConstant* Metallic = AddMaterialExpression<UMaterialExpressionConstant>(*Material);
			Metallic->R = InSettings.InputMetallic.GetValue();
			UMaterialExpressionMakeMaterialAttributes* Make = AddMaterialExpression<UMaterialExpressionMakeMaterialAttributes>(*Material);
			Make->Metallic.Connect(0, Metallic);
			Layers->Input.Connect(0, Make);
		}

		if (InSettings.InputPayloadValue.IsSet())
		{
			UMaterialExpressionConstant* Value = AddMaterialExpression<UMaterialExpressionConstant>(*Material);
			Value->R = InSettings.InputPayloadValue.GetValue();
			UMaterialExpressionAggregate* Make = AddMaterialExpression<UMaterialExpressionAggregate>(*Material);
			InitMakeFirstAttribute(*Make, InSettings.PayloadAggregate, Value);
			Layers->Input.Connect(0, Make);
		}

		Layers->RebuildLayerGraph(false);

		if (InSettings.bUnpackPayloadIntoRoughness)
		{
			UMaterialExpressionAggregate* Break = AddMaterialExpression<UMaterialExpressionAggregate>(*Material);
			InitBreakFirstAttribute(*Break, InSettings.PayloadAggregate, Layers);
			Material->GetEditorOnlyData()->Roughness.Connect(1, Break);
		}
		else
		{
			Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, Layers);
		}
		return Material;
	}

	/**
	 * Translates InMaterial, whose cached expression data is up to date, and returns the generated Material.ush. Empty on
	 * failure, with the errors in OutErrors. OutCompilationOutput, when given, receives the compilation output.
	 */
	static FString TranslateUpdatedMaterialSource(UMaterial& InMaterial, TArray<FString>& OutErrors, FMaterialCompilationOutput* OutCompilationOutput = nullptr)
	{
		FMaterialResource Resource;
		Resource.SetMaterial(&InMaterial, nullptr, GMaxRHIShaderPlatform, EMaterialQualityLevel::High);

		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);

		FMaterialShaderMapId ShaderMapId;
		Resource.BuildShaderMapId(ShaderMapId, nullptr);

		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = GetMaxSupportedFeatureLevel(Resource.GetShaderPlatform());
		Params.QualityLevel = Resource.GetQualityLevel();
		Params.StaticParameters = &StaticParameters;
		Params.ShaderMapId = &ShaderMapId;
		Params.OutCompileErrors = &OutErrors;
		Params.bForceDisableTranslationDDC = true;

		FMaterialCompilationOutput CompilationOutput;
		TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
		if (MaterialTranslation::TranslateMaterialToHLSL(Params, CompilationOutput, MaterialEnvironment) != MaterialTranslation::EMaterialTranslationResult::Succeeded || !MaterialEnvironment.IsValid())
		{
			// The legacy translator reports its errors on the material resource.
			for (FString const& Error : Resource.GetCompileErrors())
			{
				OutErrors.AddUnique(Error);
			}
			return FString();
		}

		if (OutCompilationOutput)
		{
			*OutCompilationOutput = CompilationOutput;
		}

		const FString* Source = MaterialEnvironment->IncludeVirtualPathToContentsMap.Find(TEXT("/Engine/Generated/Material.ush"));
		return Source ? *Source : FString();
	}

	/** Updates the cached expression data of InMaterial, then translates it, see TranslateUpdatedMaterialSource. */
	static FString TranslateMaterialSource(UMaterial& InMaterial, TArray<FString>& OutErrors)
	{
		InMaterial.UpdateCachedExpressionData();
		return TranslateUpdatedMaterialSource(InMaterial, OutErrors);
	}

	/** Returns the first line of InSource containing InFragment, without its line terminator, or empty when there is none. */
	static FString FindLineContaining(FString const& InSource, TCHAR const* InFragment)
	{
		const int32 Position = InSource.Find(InFragment, ESearchCase::CaseSensitive);
		if (Position == INDEX_NONE)
		{
			return FString();
		}
		const int32 LineStart = InSource.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromEnd, Position) + 1;
		int32 LineEnd = InSource.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Position);
		if (LineEnd == INDEX_NONE)
		{
			LineEnd = InSource.Len();
		}
		return InSource.Mid(LineStart, LineEnd - LineStart).TrimStartAndEnd();
	}

	/** The constants a stack is expected to assign to the pixel attributes, see CreateBlend for what each one tells. */
	struct FExpectedAttributes
	{
		float Roughness = 0.0f;
		float Metallic = DefaultMetallic;
		float Specular = DefaultSpecular;
		float Anisotropy = DefaultAnisotropy;
	};

	static void TestAttribute(FAutomationTestBase& InOutTest, FString const& InSource, TCHAR const* InTranslator, TCHAR const* InAttribute, float InExpected)
	{
		const FString Line = FindLineContaining(InSource, *FString::Printf(TEXT("PixelMaterialInputs.%s ="), InAttribute));


		// The translators print constants with different digit counts and suffixes ("0.0000000f", "0.12500000f.r.r"),
		// so compare the leading number, not the text.
		FString Assigned;
		Line.Split(TEXT("="), nullptr, &Assigned);
		Assigned.TrimStartAndEndInline();
		const bool bIsConstant = !Assigned.IsEmpty() && FChar::IsDigit(Assigned[0]);

		InOutTest.TestTrue(
			FString::Printf(TEXT("%s translator: %s is %f (generated: %s)"), InTranslator, InAttribute, InExpected, *Line),
			bIsConstant && FMath::IsNearlyEqual(FCString::Atof(*Assigned), InExpected));
	}

	/** Translates InStack with one translator and checks it assigns InExpected. */
	static void TestStackTranslation(FAutomationTestBase& InOutTest, FMaterialLayersFunctions const& InStack, bool bInUseNewTranslator, FExpectedAttributes const& InExpected, FLayersNodeSettings const& InSettings = FLayersNodeSettings())
	{
		TCHAR const* Translator = bInUseNewTranslator ? TEXT("New") : TEXT("Legacy");
		TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(InStack, bInUseNewTranslator, InSettings);

		TArray<FString> Errors;
		const FString Source = TranslateMaterialSource(*Material, Errors);
		for (FString const& Error : Errors)
		{
			InOutTest.AddError(FString::Printf(TEXT("%s translator: %s"), Translator, *Error));
		}
		if (Source.IsEmpty())
		{
			InOutTest.AddError(FString::Printf(TEXT("%s translator: translation failed."), Translator));
			return;
		}

		TestAttribute(InOutTest, Source, Translator, TEXT("Roughness"), InExpected.Roughness);
		TestAttribute(InOutTest, Source, Translator, TEXT("Metallic"), InExpected.Metallic);
		TestAttribute(InOutTest, Source, Translator, TEXT("Specular"), InExpected.Specular);
		TestAttribute(InOutTest, Source, Translator, TEXT("Anisotropy"), InExpected.Anisotropy);
	}

	/** Translates InStack with both translators and checks each assigns InExpected. */
	static void TestStack(FAutomationTestBase& InOutTest, FMaterialLayersFunctions const& InStack, FExpectedAttributes const& InExpected)
	{
		for (const bool bUseNewTranslator : { false, true })
		{
			if (bUseNewTranslator && !IsNewTranslatorAvailable())
			{
				InOutTest.AddInfo(TEXT("New translator skipped: legacy support is enforced for every translation (r.Material.Translator.EnforceLegacySupport)."));
				continue;
			}
			TestStackTranslation(InOutTest, InStack, bUseNewTranslator, InExpected);
		}
	}

	/** Translates InStack with the legacy translator under InSettings and checks it fails with the new-translator-only error. */
	static void TestLegacyRejects(FAutomationTestBase& InOutTest, FMaterialLayersFunctions const& InStack, FLayersNodeSettings const& InSettings)
	{
		TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(InStack, false, InSettings);

		TArray<FString> Errors;
		const FString Source = TranslateMaterialSource(*Material, Errors);

		bool bHasNewTranslatorError = false;
		for (FString const& Error : Errors)
		{
			InOutTest.AddInfo(FString::Printf(TEXT("Legacy translator error: %s"), *Error));
			bHasNewTranslatorError |= Error.Contains(TEXT("require the new material translator"));
		}
		InOutTest.TestTrue(TEXT("Legacy translator: translation fails"), Source.IsEmpty());
		InOutTest.TestTrue(TEXT("Legacy translator: the new material translator is asked for"), bHasNewTranslatorError);
	}

	/** The layers and blends the tests stack, each with its own id. */
	struct FStackFunctions
	{
		static constexpr float LayerIds[] = { 0.125f, 0.25f, 0.375f, 0.625f };
		static constexpr float BlendIds[] = { 0.75f, 0.875f, 0.9375f };

		FStackFunctions()
		{
			for (const float LayerId : LayerIds)
			{
				Layers.Add(CreateLayer(LayerId));
			}
			for (const float BlendId : BlendIds)
			{
				Blends.Add(CreateBlend(BlendId));
			}
		}

		UMaterialFunctionInterface* Layer(int32 InIndex) const
		{
			return Layers[InIndex].Get();
		}

		UMaterialFunctionInterface* Blend(int32 InIndex) const
		{
			return Blends[InIndex].Get();
		}

		TArray<TStrongObjectPtr<UMaterialFunction>> Layers;
		TArray<TStrongObjectPtr<UMaterialFunction>> Blends;
	};

	static FMaterialAggregateAttribute MakeAttribute(FName InName, EMaterialAggregateAttributeType InType, FVector4f const& InDefaultValue)
	{
		FMaterialAggregateAttribute Attribute;
		Attribute.Name = InName;
		Attribute.Type = InType;
		Attribute.DefaultValue = InDefaultValue;
		return Attribute;
	}

	/** A transient aggregate with a single Float1 attribute. Each call returns a distinct aggregate. */
	static TStrongObjectPtr<UMaterialAggregate> CreateTestAggregate(FName InAttributeName)
	{
		TStrongObjectPtr<UMaterialAggregate> Aggregate(NewObject<UMaterialAggregate>(GetTransientPackage(), NAME_None, RF_Transient));
		Aggregate->Attributes.Add(MakeAttribute(InAttributeName, EMaterialAggregateAttributeType::Float1, FVector4f(0.0f, 0.0f, 0.0f, 0.0f)));
		return Aggregate;
	}

	static UMaterialExpressionFunctionInput* AddAggregateInput(UMaterialFunction& InOutFunction, FName InName, UMaterialAggregate* InAggregate, EBlendInputRelevance InRelevance, int32 InSortPriority)
	{
		UMaterialExpressionFunctionInput* Input = AddFunctionExpression<UMaterialExpressionFunctionInput>(InOutFunction);
		Input->InputName = InName;
		Input->InputType = FunctionInput_Aggregate;
		Input->InputAggregate = InAggregate;
		Input->BlendInputRelevance = InRelevance;
		Input->SortPriority = InSortPriority;
		Input->ConditionallyGenerateId(true);
		return Input;
	}

	/** Declares InAggregate on every output of InOutFunction. */
	static void SetOutputAggregate(UMaterialFunction& InOutFunction, UMaterialAggregate* InAggregate)
	{
		for (UMaterialExpression* Expression : InOutFunction.GetExpressions())
		{
			if (UMaterialExpressionFunctionOutput* Output = Cast<UMaterialExpressionFunctionOutput>(Expression))
			{
				Output->OutputAggregate = InAggregate;
			}
		}
	}

	/** Checks MatchesSignature returns InExpectMatch, with an error exactly when it does not match. */
	static void TestSignature(FAutomationTestBase& InOutTest, TCHAR const* InCase, UMaterialFunctionInterface* InFunction, UE::MaterialLayers::FLayerSignature const& InSignature, bool bInIsBlend, bool bInExpectMatch)
	{
		FText Error;
		const bool bMatches = UE::MaterialLayers::MatchesSignature(InFunction, InSignature, bInIsBlend, Error);
		InOutTest.TestEqual(FString::Printf(TEXT("%s: matches"), InCase), bMatches, bInExpectMatch);
		InOutTest.TestEqual(FString::Printf(TEXT("%s: error reported (%s)"), InCase, *Error.ToString()), !Error.IsEmpty(), !bInExpectMatch);
	}

	/** The inputs of InFunction in the order a function call lists them. */
	static TArray<FFunctionExpressionInput> GetFunctionInputs(UMaterialFunctionInterface const& InFunction)
	{
		TArray<FFunctionExpressionInput> Inputs;
		TArray<FFunctionExpressionOutput> Outputs;
		InFunction.GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(Inputs, Outputs);
		return Inputs;
	}

	/** The Make Material Attributes node of a function built by CreateLayer or CreateBlend, or null after reporting the miss on InOutTest. */
	static UMaterialExpressionMakeMaterialAttributes* FindMakeAttributes(FAutomationTestBase& InOutTest, UMaterialFunction& InFunction)
	{
		for (UMaterialExpression* Expression : InFunction.GetExpressions())
		{
			if (UMaterialExpressionMakeMaterialAttributes* Make = Cast<UMaterialExpressionMakeMaterialAttributes>(Expression))
			{
				return Make;
			}
		}
		InOutTest.AddError(FString::Printf(TEXT("%s has no Make Material Attributes node."), *InFunction.GetName()));
		return nullptr;
	}

	/** Adds a read-only input of InAggregate to InOutFunction and returns the node reading its first attribute, on output 1. */
	static UMaterialExpressionAggregate* AddReadOnlyRead(UMaterialFunction& InOutFunction, UMaterialAggregate* InAggregate, int32 InSortPriority)
	{
		UMaterialExpressionFunctionInput* Input = AddAggregateInput(InOutFunction, TEXT("ReadOnly"), InAggregate, EBlendInputRelevance::ReadOnly, InSortPriority);
		UMaterialExpressionAggregate* Read = AddFunctionExpression<UMaterialExpressionAggregate>(InOutFunction);
		InitBreakFirstAttribute(*Read, InAggregate, Input);
		return Read;
	}

	/** A material layer whose Roughness is the first attribute of its read-only input of InReadOnlyAggregate. A failure to build it is reported on InOutTest. */
	static TStrongObjectPtr<UMaterialFunction> CreateReaderLayer(FAutomationTestBase& InOutTest, UMaterialAggregate* InReadOnlyAggregate)
	{
		TStrongObjectPtr<UMaterialFunction> Function = CreateLayer(0.0f);
		UMaterialExpressionAggregate* Read = AddReadOnlyRead(*Function, InReadOnlyAggregate, 0);
		if (UMaterialExpressionMakeMaterialAttributes* Make = FindMakeAttributes(InOutTest, *Function))
		{
			Make->Roughness.Connect(1, Read);
		}
		return Function;
	}

	/** A material layer over InAggregate that returns InValue in the first attribute. */
	static TStrongObjectPtr<UMaterialFunction> CreatePayloadLayer(UMaterialAggregate* InAggregate, float InValue)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
		Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);

		UMaterialExpressionConstant* Value = AddFunctionExpression<UMaterialExpressionConstant>(*Function);
		Value->R = InValue;
		UMaterialExpressionAggregate* Make = AddFunctionExpression<UMaterialExpressionAggregate>(*Function);
		InitMakeFirstAttribute(*Make, InAggregate, Value);

		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->OutputAggregate = InAggregate;
		Output->A.Connect(0, Make);
		Output->ConditionallyGenerateId(true);
		return Function;
	}

	/**
	 * A layer blend over InAggregate that returns Top - Bottom in the first attribute, so the result tells the two inputs apart.
	 * Tagged, the inputs are named and tagged Bottom and Top. Untagged, they are General inputs First and Second, taken in order.
	 */
	static TStrongObjectPtr<UMaterialFunction> CreatePayloadBlend(UMaterialAggregate* InAggregate, bool bInTagged)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
		Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);

		UMaterialExpressionFunctionInput* Bottom = AddAggregateInput(*Function, bInTagged ? TEXT("Bottom") : TEXT("First"), InAggregate, bInTagged ? EBlendInputRelevance::Bottom : EBlendInputRelevance::General, 0);
		UMaterialExpressionFunctionInput* Top = AddAggregateInput(*Function, bInTagged ? TEXT("Top") : TEXT("Second"), InAggregate, bInTagged ? EBlendInputRelevance::Top : EBlendInputRelevance::General, 1);

		UMaterialExpressionAggregate* BottomValue = AddFunctionExpression<UMaterialExpressionAggregate>(*Function);
		InitBreakFirstAttribute(*BottomValue, InAggregate, Bottom);
		UMaterialExpressionAggregate* TopValue = AddFunctionExpression<UMaterialExpressionAggregate>(*Function);
		InitBreakFirstAttribute(*TopValue, InAggregate, Top);

		UMaterialExpressionSubtract* Difference = AddFunctionExpression<UMaterialExpressionSubtract>(*Function);
		Difference->A.Connect(1, TopValue);
		Difference->B.Connect(1, BottomValue);

		UMaterialExpressionAggregate* Make = AddFunctionExpression<UMaterialExpressionAggregate>(*Function);
		InitMakeFirstAttribute(*Make, InAggregate, Difference);

		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->OutputAggregate = InAggregate;
		Output->A.Connect(0, Make);
		Output->ConditionallyGenerateId(true);
		return Function;
	}

	/** A material layer whose Roughness is a scalar parameter. */
	static TStrongObjectPtr<UMaterialFunction> CreateParameterLayer(FName InParameterName, float InDefaultValue)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
		Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);

		UMaterialExpressionScalarParameter* Roughness = AddFunctionExpression<UMaterialExpressionScalarParameter>(*Function);
		Roughness->ParameterName = InParameterName;
		Roughness->DefaultValue = InDefaultValue;

		UMaterialExpressionMakeMaterialAttributes* Make = AddFunctionExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
		Make->Roughness.Connect(0, Roughness);

		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, Make);
		Output->ConditionallyGenerateId(true);
		return Function;
	}

	/** A material function that returns its scalar input, which defaults to InDefaultValue when the call leaves it unconnected. */
	static TStrongObjectPtr<UMaterialFunction> CreatePassThroughFunction(float InDefaultValue)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));

		UMaterialExpressionFunctionInput* Input = AddFunctionExpression<UMaterialExpressionFunctionInput>(*Function);
		Input->InputName = TEXT("Value");
		Input->InputType = FunctionInput_Scalar;
		Input->PreviewValue = FVector4f(InDefaultValue, 0.0f, 0.0f, 0.0f);
		Input->bUsePreviewValueAsDefault = true;
		Input->ConditionallyGenerateId(true);

		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, Input);
		Output->ConditionallyGenerateId(true);
		return Function;
	}

	/** A material layer whose Roughness is InRoughness passed through a call of InFunction, see CreatePassThroughFunction. */
	static TStrongObjectPtr<UMaterialFunction> CreateCallingLayer(UMaterialFunction& InFunction, float InRoughness)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
		Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);

		UMaterialExpressionConstant* Roughness = AddFunctionExpression<UMaterialExpressionConstant>(*Function);
		Roughness->R = InRoughness;

		UMaterialExpressionMaterialFunctionCall* Call = AddFunctionExpression<UMaterialExpressionMaterialFunctionCall>(*Function);
		Call->SetMaterialFunction(&InFunction);
		Call->FunctionInputs[0].Input.Connect(0, Roughness);

		UMaterialExpressionMakeMaterialAttributes* Make = AddFunctionExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
		Make->Roughness.Connect(0, Call);

		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, Make);
		Output->ConditionallyGenerateId(true);
		return Function;
	}

	/** Every function call expression that exists now, to tell which ones a later step creates. */
	static TSet<const UMaterialExpressionMaterialFunctionCall*> FindFunctionCallExpressions()
	{
		TSet<const UMaterialExpressionMaterialFunctionCall*> Calls;
		for (TObjectIterator<UMaterialExpressionMaterialFunctionCall> It; It; ++It)
		{
			Calls.Add(*It);
		}
		return Calls;
	}

	/** The function call expressions that exist now and are not in InKnownCalls. */
	static int32 CountNewFunctionCallExpressions(const TSet<const UMaterialExpressionMaterialFunctionCall*>& InKnownCalls)
	{
		int32 Count = 0;
		for (TObjectIterator<UMaterialExpressionMaterialFunctionCall> It; It; ++It)
		{
			if (!InKnownCalls.Contains(*It))
			{
				++Count;
			}
		}
		return Count;
	}

	/** Returns true, after noting the skip, when the new translator cannot run alone. */
	static bool SkipWithoutNewTranslator(FAutomationTestBase& InOutTest)
	{
		if (IsNewTranslatorAvailable())
		{
			return false;
		}
		InOutTest.AddInfo(TEXT("New translator skipped: legacy support is enforced for every translation (r.Material.Translator.EnforceLegacySupport)."));
		return true;
	}

	/** Translates InStack with the new translator under InSettings, which unpack the payload into Roughness, and checks Roughness is InExpected. */
	static void TestPayloadRoughness(FAutomationTestBase& InOutTest, TCHAR const* InCase, FMaterialLayersFunctions const& InStack, FLayersNodeSettings const& InSettings, float InExpected)
	{
		TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(InStack, true, InSettings);

		TArray<FString> Errors;
		const FString Source = TranslateMaterialSource(*Material, Errors);
		for (FString const& Error : Errors)
		{
			InOutTest.AddError(FString::Printf(TEXT("%s: %s"), InCase, *Error));
		}
		if (Source.IsEmpty())
		{
			InOutTest.AddError(FString::Printf(TEXT("%s: translation failed."), InCase));
			return;
		}
		TestAttribute(InOutTest, Source, InCase, TEXT("Roughness"), InExpected);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackNullMiddleLayerTest,
	"Engine.Materials.LayerStack.NullMiddleLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackNullMiddleLayerTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A layer slot with no function is dropped together with its blend: Blend1(Layer0, Layer2).
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack(
		{ Functions.Layer(0), nullptr, Functions.Layer(2) },
		{ Functions.Blend(0), Functions.Blend(1) });

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[2];
	Expected.Metallic = FStackFunctions::LayerIds[0];
	Expected.Specular = FStackFunctions::BlendIds[1];
	TestStack(*this, Stack, Expected);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackDisabledMiddleLayerTest,
	"Engine.Materials.LayerStack.DisabledMiddleLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackDisabledMiddleLayerTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A hidden layer is dropped together with its blend, and the blends above it keep their own layers:
	// Blend2(Blend1(Layer0, Layer2), Layer3).
	const FStackFunctions Functions;
	FMaterialLayersFunctions Stack = MakeStack(
		{ Functions.Layer(0), Functions.Layer(1), Functions.Layer(2), Functions.Layer(3) },
		{ Functions.Blend(0), Functions.Blend(1), Functions.Blend(2) });
	Stack.SetBlendedLayerVisibility(1, false);

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[3];
	Expected.Metallic = FStackFunctions::LayerIds[2];
	Expected.Specular = FStackFunctions::BlendIds[2];
	Expected.Anisotropy = FStackFunctions::LayerIds[0];
	TestStack(*this, Stack, Expected);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackOpaqueMiddleLayerTest,
	"Engine.Materials.LayerStack.OpaqueMiddleLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackOpaqueMiddleLayerTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A layer with no blend is opaque, the blend above it takes the layer itself as its bottom: Blend1(Layer1, Layer2).
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack(
		{ Functions.Layer(0), Functions.Layer(1), Functions.Layer(2) },
		{ nullptr, Functions.Blend(1) });

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[2];
	Expected.Metallic = FStackFunctions::LayerIds[1];
	Expected.Specular = FStackFunctions::BlendIds[1];
	TestStack(*this, Stack, Expected);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackOpaqueTopLayerTest,
	"Engine.Materials.LayerStack.OpaqueTopLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackOpaqueTopLayerTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// An opaque top layer hides the blended layers below it: the result is Layer2 alone, not Blend0(Layer0, Layer1).
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack(
		{ Functions.Layer(0), Functions.Layer(1), Functions.Layer(2) },
		{ Functions.Blend(0), nullptr });

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[2];
	TestStack(*this, Stack, Expected);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackInactiveBackgroundIsRejectedTest,
	"Engine.Materials.LayerStack.InactiveBackgroundIsRejected",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackInactiveBackgroundIsRejectedTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// With no background the first active layer would keep a blend with nothing below it, and every blend above would
	// be paired with the wrong layer. Both translators refuse the layout. The new one also logs the validation warning.
	if (IsNewTranslatorAvailable())
	{
		AddExpectedError(TEXT("LayerValidation:Invalid number of layers"), EAutomationExpectedErrorFlags::Contains, 0);
	}

	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack(
		{ nullptr, Functions.Layer(1), Functions.Layer(2) },
		{ Functions.Blend(0), Functions.Blend(1) });

	for (const bool bUseNewTranslator : { false, true })
	{
		TCHAR const* Translator = bUseNewTranslator ? TEXT("New") : TEXT("Legacy");
		if (bUseNewTranslator && !IsNewTranslatorAvailable())
		{
			AddInfo(TEXT("New translator skipped: legacy support is enforced for every translation (r.Material.Translator.EnforceLegacySupport)."));
			continue;
		}

		TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(Stack, bUseNewTranslator);

		TArray<FString> Errors;
		const FString Source = TranslateMaterialSource(*Material, Errors);
		for (FString const& Error : Errors)
		{
			AddInfo(FString::Printf(TEXT("%s translator error: %s"), Translator, *Error));
		}
		TestTrue(FString::Printf(TEXT("%s translator: translation fails"), Translator), Source.IsEmpty());
		TestTrue(FString::Printf(TEXT("%s translator: an error is reported"), Translator), Errors.Num() > 0);
	}
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureExistingLayerMatchesTest,
	"Engine.Materials.LayerStack.SignatureExistingLayerMatches",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureExistingLayerMatchesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// Layers and blends written before the read-only input existed keep working under a node with the default signature.
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	TStrongObjectPtr<UMaterialFunction> Blend = CreateBlend(0.5f);
	const UE::MaterialLayers::FLayerSignature Signature;
	TestSignature(*this, TEXT("Layer"), Layer.Get(), Signature, false, true);
	TestSignature(*this, TEXT("Blend"), Blend.Get(), Signature, true, true);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureNullFunctionMatchesTest,
	"Engine.Materials.LayerStack.SignatureNullFunctionMatches",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureNullFunctionMatchesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateA = CreateTestAggregate(TEXT("A"));
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	UE::MaterialLayers::FLayerSignature Signature;
	Signature.Payload = AggregateA.Get();
	Signature.ReadOnly = AggregateB.Get();
	TestSignature(*this, TEXT("Null layer"), nullptr, Signature, false, true);
	TestSignature(*this, TEXT("Null blend"), nullptr, Signature, true, true);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureOmittedReadOnlyMatchesTest,
	"Engine.Materials.LayerStack.SignatureOmittedReadOnlyMatches",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureOmittedReadOnlyMatchesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A layer may ignore the read-only data the node passes.
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	UE::MaterialLayers::FLayerSignature Signature;
	Signature.ReadOnly = AggregateB.Get();
	TestSignature(*this, TEXT("Layer without a read-only input"), Layer.Get(), Signature, false, true);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureReadOnlyMatchesTest,
	"Engine.Materials.LayerStack.SignatureReadOnlyMatches",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureReadOnlyMatchesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddAggregateInput(*Layer, TEXT("ReadOnly"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 0);
	UE::MaterialLayers::FLayerSignature Signature;
	Signature.ReadOnly = AggregateB.Get();
	TestSignature(*this, TEXT("Read-only input of the node's aggregate"), Layer.Get(), Signature, false, true);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureReadOnlyWrongAggregateTest,
	"Engine.Materials.LayerStack.SignatureReadOnlyWrongAggregate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureReadOnlyWrongAggregateTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialAggregate> AggregateC = CreateTestAggregate(TEXT("C"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddAggregateInput(*Layer, TEXT("ReadOnly"), AggregateC.Get(), EBlendInputRelevance::ReadOnly, 0);
	UE::MaterialLayers::FLayerSignature Signature;
	Signature.ReadOnly = AggregateB.Get();
	TestSignature(*this, TEXT("Read-only input of another aggregate"), Layer.Get(), Signature, false, false);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureReadOnlyWithoutNodePinTest,
	"Engine.Materials.LayerStack.SignatureReadOnlyWithoutNodePin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureReadOnlyWithoutNodePinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddAggregateInput(*Layer, TEXT("ReadOnly"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 0);
	const UE::MaterialLayers::FLayerSignature Signature;
	TestSignature(*this, TEXT("Read-only input under a node without read-only data"), Layer.Get(), Signature, false, false);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureTwoReadOnlyInputsTest,
	"Engine.Materials.LayerStack.SignatureTwoReadOnlyInputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureTwoReadOnlyInputsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddAggregateInput(*Layer, TEXT("ReadOnly0"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 0);
	AddAggregateInput(*Layer, TEXT("ReadOnly1"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 1);
	UE::MaterialLayers::FLayerSignature Signature;
	Signature.ReadOnly = AggregateB.Get();
	TestSignature(*this, TEXT("Two read-only inputs"), Layer.Get(), Signature, false, false);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureReadOnlyNotAggregateTest,
	"Engine.Materials.LayerStack.SignatureReadOnlyNotAggregate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureReadOnlyNotAggregateTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddBlendInput(*Layer, TEXT("ReadOnly"), EBlendInputRelevance::ReadOnly, 0);
	UE::MaterialLayers::FLayerSignature Signature;
	Signature.ReadOnly = AggregateB.Get();
	TestSignature(*this, TEXT("MaterialAttributes input tagged read-only"), Layer.Get(), Signature, false, false);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureUserPayloadTest,
	"Engine.Materials.LayerStack.SignatureUserPayload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureUserPayloadTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateA = CreateTestAggregate(TEXT("A"));
	TStrongObjectPtr<UMaterialAggregate> AggregateC = CreateTestAggregate(TEXT("C"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddAggregateInput(*Layer, TEXT("Payload"), AggregateA.Get(), EBlendInputRelevance::General, 0);
	SetOutputAggregate(*Layer, AggregateA.Get());

	UE::MaterialLayers::FLayerSignature SignatureA;
	SignatureA.Payload = AggregateA.Get();
	TestSignature(*this, TEXT("Payload A under a node with payload A"), Layer.Get(), SignatureA, false, true);

	const UE::MaterialLayers::FLayerSignature SignatureMaterialAttributes;
	TestSignature(*this, TEXT("Payload A under a node with MaterialAttributes"), Layer.Get(), SignatureMaterialAttributes, false, false);

	UE::MaterialLayers::FLayerSignature SignatureC;
	SignatureC.Payload = AggregateC.Get();
	TestSignature(*this, TEXT("Payload A under a node with payload C"), Layer.Get(), SignatureC, false, false);

	// The node's Input is wired into the first input that is not read-only, so a scalar sorted before the payload input cannot match.
	TStrongObjectPtr<UMaterialFunction> ScalarFirstLayer = CreateLayer(0.5f);
	// Qualified: MaterialFinalTests.cpp has a file-scope using directive and a helper of the same name, which collide in a unity build
	UMaterialExpressionFunctionInput* Scalar = MaterialLayerStackTests::AddFunctionExpression<UMaterialExpressionFunctionInput>(*ScalarFirstLayer);
	Scalar->InputName = TEXT("Scalar");
	Scalar->InputType = FunctionInput_Scalar;
	Scalar->SortPriority = 0;
	Scalar->ConditionallyGenerateId(true);
	AddAggregateInput(*ScalarFirstLayer, TEXT("Payload"), AggregateA.Get(), EBlendInputRelevance::General, 1);
	SetOutputAggregate(*ScalarFirstLayer, AggregateA.Get());
	TestSignature(*this, TEXT("Scalar input before payload A under a node with payload A"), ScalarFirstLayer.Get(), SignatureA, false, false);
	TestSignature(*this, TEXT("Scalar input before payload A as a blend"), ScalarFirstLayer.Get(), SignatureA, true, true);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignatureSameAggregateBothRolesTest,
	"Engine.Materials.LayerStack.SignatureSameAggregateBothRoles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignatureSameAggregateBothRolesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// The relevance tag, not the aggregate, tells the read-only input from the payload inputs.
	TStrongObjectPtr<UMaterialAggregate> AggregateA = CreateTestAggregate(TEXT("A"));
	TStrongObjectPtr<UMaterialFunction> Blend(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	Blend->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);
	UMaterialExpressionFunctionInput* Bottom = AddAggregateInput(*Blend, TEXT("Bottom"), AggregateA.Get(), EBlendInputRelevance::Bottom, 0);
	AddAggregateInput(*Blend, TEXT("Top"), AggregateA.Get(), EBlendInputRelevance::Top, 1);
	UMaterialExpressionFunctionInput* ReadOnlyExpression = AddAggregateInput(*Blend, TEXT("ReadOnly"), AggregateA.Get(), EBlendInputRelevance::ReadOnly, 2);

	UMaterialExpressionFunctionOutput* Output = MaterialLayerStackTests::AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Blend);
	Output->OutputName = TEXT("Result");
	Output->OutputAggregate = AggregateA.Get();
	Output->A.Connect(0, Bottom);
	Output->ConditionallyGenerateId(true);

	UE::MaterialLayers::FLayerSignature Signature;
	Signature.Payload = AggregateA.Get();
	Signature.ReadOnly = AggregateA.Get();
	TestSignature(*this, TEXT("Blend with payload and read-only of one aggregate"), Blend.Get(), Signature, true, true);

	TArray<FFunctionExpressionInput> Inputs = GetFunctionInputs(*Blend);
	FFunctionExpressionInput const* ReadOnlyInput = UE::MaterialLayers::FindReadOnlyInput(Inputs);
	TestTrue(TEXT("FindReadOnlyInput returns the tagged input"), ReadOnlyInput && ReadOnlyInput->ExpressionInput == ReadOnlyExpression);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignaturePayloadPinSkipsReadOnlyTest,
	"Engine.Materials.LayerStack.SignaturePayloadPinSkipsReadOnly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignaturePayloadPinSkipsReadOnlyTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddAggregateInput(*Layer, TEXT("ReadOnly"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 0);
	UMaterialExpressionBreakMaterialAttributes* PayloadBreak = AddBlendInput(*Layer, TEXT("Payload"), EBlendInputRelevance::General, 1);
	UMaterialExpressionFunctionInput const* PayloadInput = Cast<UMaterialExpressionFunctionInput>(PayloadBreak->MaterialAttributes.Expression);

	TArray<FFunctionExpressionInput> Inputs = GetFunctionInputs(*Layer);
	FFunctionExpressionInput const* PayloadPin = UE::MaterialLayers::FindLayerPayloadInput(Inputs);
	TestTrue(TEXT("FindLayerPayloadInput returns the MaterialAttributes input"), PayloadPin && PayloadPin->ExpressionInput == PayloadInput);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSignaturePackageFilterTest,
	"Engine.Materials.LayerStack.SignaturePackageFilter",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSignaturePackageFilterTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateA = CreateTestAggregate(TEXT("A"));
	UE::MaterialLayers::FLayerSignature SignatureA;
	SignatureA.Payload = AggregateA.Get();
	const UE::MaterialLayers::FLayerSignature SignatureMaterialAttributes;

	const TArray<FName> NoDependencies;
	const TArray<FName> DependsOnA = { TEXT("/Engine/Unrelated"), AggregateA->GetPackage()->GetFName() };

	TestFalse(TEXT("Payload A, no dependencies"), UE::MaterialLayers::CanPackageMatchSignature(NoDependencies, SignatureA));
	TestTrue(TEXT("Payload A, depends on A's package"), UE::MaterialLayers::CanPackageMatchSignature(DependsOnA, SignatureA));
	TestTrue(TEXT("MaterialAttributes, no dependencies"), UE::MaterialLayers::CanPackageMatchSignature(NoDependencies, SignatureMaterialAttributes));
	TestTrue(TEXT("MaterialAttributes, depends on A's package"), UE::MaterialLayers::CanPackageMatchSignature(DependsOnA, SignatureMaterialAttributes));
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackLegacyRejectsReadOnlyInputTest,
	"Engine.Materials.LayerStack.LegacyRejectsReadOnlyInput",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackLegacyRejectsReadOnlyInputTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack({ Functions.Layer(0), Functions.Layer(1) }, { Functions.Blend(0) });

	FLayersNodeSettings Settings;
	Settings.ReadOnlyAggregate = AggregateB.Get();
	Settings.ReadOnlyConnection = AggregateB.Get();
	TestLegacyRejects(*this, Stack, Settings);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackLegacyRejectsPayloadAggregateTest,
	"Engine.Materials.LayerStack.LegacyRejectsPayloadAggregate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackLegacyRejectsPayloadAggregateTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A pass-through stack, so the payload aggregate is the only thing legacy cannot translate.
	TStrongObjectPtr<UMaterialAggregate> AggregateA = CreateTestAggregate(TEXT("A"));
	const FMaterialLayersFunctions Stack = MakeStack({ nullptr }, {});

	FLayersNodeSettings Settings;
	Settings.PayloadAggregate = AggregateA.Get();
	TestLegacyRejects(*this, Stack, Settings);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackLegacyIgnoresClearedReadOnlyPinTest,
	"Engine.Materials.LayerStack.LegacyIgnoresClearedReadOnlyPin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackLegacyIgnoresClearedReadOnlyPinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A connection left on the ReadOnly pin after its aggregate was cleared is not an input: Blend0(Layer0, Layer1).
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack({ Functions.Layer(0), Functions.Layer(1) }, { Functions.Blend(0) });

	FLayersNodeSettings Settings;
	Settings.ReadOnlyConnection = AggregateB.Get();

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[1];
	Expected.Metallic = FStackFunctions::LayerIds[0];
	Expected.Specular = FStackFunctions::BlendIds[0];
	TestStackTranslation(*this, Stack, false, Expected, Settings);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackClearingReadOnlyAggregateDisconnectsPinTest,
	"Engine.Materials.LayerStack.ClearingReadOnlyAggregateDisconnectsPin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackClearingReadOnlyAggregateDisconnectsPinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// The graph only syncs inputs that have a pin, so the connection of the hidden ReadOnly pin would otherwise outlive its source.
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialExpressionMaterialAttributeLayers> Node(NewObject<UMaterialExpressionMaterialAttributeLayers>(GetTransientPackage(), NAME_None, RF_Transient));
	Node->ReadOnlyAggregate = AggregateB.Get();
	UMaterialExpressionConstant* Source = NewObject<UMaterialExpressionConstant>(Node.Get());
	Node->ReadOnly.Connect(0, Source);
	TestTrue(TEXT("The ReadOnly pin is connected"), Node->ReadOnly.Expression == Source);

	Node->ReadOnlyAggregate = nullptr;
	FProperty* ReadOnlyAggregateProperty = FindFProperty<FProperty>(UMaterialExpressionMaterialAttributeLayers::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, ReadOnlyAggregate));
	if (!ReadOnlyAggregateProperty)
	{
		AddError(TEXT("ReadOnlyAggregate property not found."));
		return false;
	}
	FPropertyChangedEvent PropertyChangedEvent(ReadOnlyAggregateProperty);
	Node->PostEditChangeProperty(PropertyChangedEvent);
	TestTrue(TEXT("Clearing ReadOnlyAggregate disconnects the ReadOnly pin"), Node->ReadOnly.Expression == nullptr);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackLegacyRejectsLayerWithReadOnlyInputTest,
	"Engine.Materials.LayerStack.LegacyRejectsLayerWithReadOnlyInput",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackLegacyRejectsLayerWithReadOnlyInputTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// Legacy wires the Input pin into the first input, here the read-only one, which would leave the payload input on its preview default.
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(FStackFunctions::LayerIds[0]);
	AddAggregateInput(*Layer, TEXT("ReadOnly"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 0);
	UMaterialExpressionBreakMaterialAttributes* Payload = AddBlendInput(*Layer, TEXT("Payload"), EBlendInputRelevance::General, 1);
	CastChecked<UMaterialExpressionFunctionInput>(Payload->MaterialAttributes.Expression)->bUsePreviewValueAsDefault = true;
	UMaterialExpressionMakeMaterialAttributes* Make = FindMakeAttributes(*this, *Layer);
	if (!Make)
	{
		return false;
	}
	Make->Metallic.Connect(BreakOutputMetallic, Payload);
	const FMaterialLayersFunctions Stack = MakeStack({ Layer.Get() }, {});

	FLayersNodeSettings Settings;
	Settings.ReadOnlyAggregate = AggregateB.Get();
	TestLegacyRejects(*this, Stack, Settings);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackBlendWithReadOnlyPassesValidationTest,
	"Engine.Materials.LayerStack.BlendWithReadOnlyPassesValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackBlendWithReadOnlyPassesValidationTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// The read-only input is not one of the two payload inputs a blend must have.
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer0 = CreateLayer(0.125f);
	TStrongObjectPtr<UMaterialFunction> Layer1 = CreateLayer(0.25f);
	TStrongObjectPtr<UMaterialFunction> Blend = CreateBlend(0.75f);
	AddAggregateInput(*Blend, TEXT("ReadOnly"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 2);
	const FMaterialLayersFunctions Stack = MakeStack({ Layer0.Get(), Layer1.Get() }, { Blend.Get() });

	TStrongObjectPtr<UMaterialExpressionMaterialAttributeLayers> Node(NewObject<UMaterialExpressionMaterialAttributeLayers>(GetTransientPackage(), NAME_None, RF_Transient));
	Node->ReadOnlyAggregate = AggregateB.Get();
	TestTrue(TEXT("Blend with Bottom, Top and ReadOnly passes validation"), Node->ValidateLayerConfiguration(Stack, nullptr, false));
	return !HasAnyErrors();
}

/** An instance is judged by its parent: its inputs aren't counted, and without a parent it is neither a layer nor a blend. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackInstanceValidationTest,
	"Engine.Materials.LayerStack.InstanceValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackInstanceValidationTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A layer with two inputs isn't valid on its own, so the instance only passes when it is seen as an instance.
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.125f);
	AddBlendInput(*Layer, TEXT("First"), EBlendInputRelevance::General, 0);
	AddBlendInput(*Layer, TEXT("Second"), EBlendInputRelevance::General, 1);
	TStrongObjectPtr<UMaterialFunction> Blend = CreateBlend(0.75f);
	TStrongObjectPtr<UMaterialFunctionInstance> LayerInstance(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UMaterialFunctionInstance> BlendInstance(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
	const FMaterialLayersFunctions Stack = MakeStack({ LayerInstance.Get(), LayerInstance.Get() }, { BlendInstance.Get() });
	TStrongObjectPtr<UMaterialExpressionMaterialAttributeLayers> Node(NewObject<UMaterialExpressionMaterialAttributeLayers>(GetTransientPackage(), NAME_None, RF_Transient));

	TArray<FString> Errors;
	TestFalse(TEXT("Instances without a parent fail validation"), Node->ValidateLayerConfiguration(Stack, nullptr, false, &Errors));
	TestTrue(TEXT("The error names the layer"), Errors.Contains(FString::Printf(TEXT("Layer 0, %s, not set for layer usage."), *LayerInstance->GetName())));
	TestTrue(TEXT("The error names the blend"), Errors.Contains(FString::Printf(TEXT("Blend 0, %s, not set for layer blend usage."), *BlendInstance->GetName())));

	LayerInstance->SetParent(Layer.Get());
	BlendInstance->SetParent(Blend.Get());
	Errors.Reset();
	TestTrue(TEXT("Instances of a layer and a blend pass validation"), Node->ValidateLayerConfiguration(Stack, nullptr, false, &Errors));
	TestTrue(TEXT("There are no errors"), Errors.IsEmpty());
	TestFalse(TEXT("The layer itself has too many inputs"), Node->ValidateLayerConfiguration(MakeStack({ Layer.Get() }, {}), nullptr, false));
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackReadOnlyMismatchFailsValidationTest,
	"Engine.Materials.LayerStack.ReadOnlyMismatchFailsValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackReadOnlyMismatchFailsValidationTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialAggregate> AggregateC = CreateTestAggregate(TEXT("C"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddAggregateInput(*Layer, TEXT("ReadOnly"), AggregateC.Get(), EBlendInputRelevance::ReadOnly, 0);
	const FMaterialLayersFunctions Stack = MakeStack({ Layer.Get() }, {});

	TStrongObjectPtr<UMaterialExpressionMaterialAttributeLayers> Node(NewObject<UMaterialExpressionMaterialAttributeLayers>(GetTransientPackage(), NAME_None, RF_Transient));
	Node->ReadOnlyAggregate = AggregateB.Get();
	TestFalse(TEXT("Layer reading C under a node passing B fails validation"), Node->ValidateLayerConfiguration(Stack, nullptr, false));

	Node->ReadOnlyAggregate = AggregateC.Get();
	TestTrue(TEXT("Layer reading C under a node passing C passes validation"), Node->ValidateLayerConfiguration(Stack, nullptr, false));
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackBlendResolveSkipsReadOnlyTest,
	"Engine.Materials.LayerStack.BlendResolveSkipsReadOnly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackBlendResolveSkipsReadOnlyTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// Untagged inputs are taken in order for Bottom and Top, the read-only input sorted first is not one of them.
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Blend(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	Blend->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);
	AddAggregateInput(*Blend, TEXT("ReadOnly"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 0);
	UMaterialExpressionBreakMaterialAttributes* FirstBreak = AddBlendInput(*Blend, TEXT("First"), EBlendInputRelevance::General, 1);
	UMaterialExpressionBreakMaterialAttributes* SecondBreak = AddBlendInput(*Blend, TEXT("Second"), EBlendInputRelevance::General, 2);
	UMaterialExpressionFunctionInput const* FirstInput = Cast<UMaterialExpressionFunctionInput>(FirstBreak->MaterialAttributes.Expression);
	UMaterialExpressionFunctionInput const* SecondInput = Cast<UMaterialExpressionFunctionInput>(SecondBreak->MaterialAttributes.Expression);

	TStrongObjectPtr<UMaterialExpressionMaterialFunctionCall> Caller(NewObject<UMaterialExpressionMaterialFunctionCall>(GetTransientPackage(), NAME_None, RF_Transient));
	Caller->MaterialFunction = Blend.Get();
	Blend->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(Caller->FunctionInputs, Caller->FunctionOutputs);

	const UMaterialExpressionMaterialAttributeLayers::FBlendCallerMAInputs Slots = UMaterialExpressionMaterialAttributeLayers::ResolveBlendCallerMAInputs(Caller.Get());
	TestTrue(TEXT("Bottom is the first untagged input"), Slots.Bottom && Slots.Bottom->ExpressionInput == FirstInput);
	TestTrue(TEXT("Top is the second untagged input"), Slots.Top && Slots.Top->ExpressionInput == SecondInput);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackReadOnlyReachesLayerTest,
	"Engine.Materials.LayerStack.ReadOnlyReachesLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackReadOnlyReachesLayerTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Reader = CreateReaderLayer(*this, AggregateB.Get());
	const FMaterialLayersFunctions Stack = MakeStack({ Reader.Get() }, {});

	FLayersNodeSettings Settings;
	Settings.ReadOnlyAggregate = AggregateB.Get();
	Settings.ReadOnlyConnection = AggregateB.Get();
	Settings.ReadOnlyValue = 0.3125f;

	FExpectedAttributes Expected;
	Expected.Roughness = 0.3125f;
	TestStackTranslation(*this, Stack, true, Expected, Settings);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackReadOnlyReachesBlendTest,
	"Engine.Materials.LayerStack.ReadOnlyReachesBlend",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackReadOnlyReachesBlendTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	// Blend0(Layer0, Layer1), whose Specular is read from the read-only input in place of the blend id.
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	const FStackFunctions Functions;
	TStrongObjectPtr<UMaterialFunction> Blend = CreateBlend(FStackFunctions::BlendIds[0]);
	UMaterialExpressionAggregate* Read = AddReadOnlyRead(*Blend, AggregateB.Get(), 2);
	UMaterialExpressionMakeMaterialAttributes* Make = FindMakeAttributes(*this, *Blend);
	if (!Make)
	{
		return false;
	}
	Make->Specular.Connect(1, Read);
	const FMaterialLayersFunctions Stack = MakeStack({ Functions.Layer(0), Functions.Layer(1) }, { Blend.Get() });

	FLayersNodeSettings Settings;
	Settings.ReadOnlyAggregate = AggregateB.Get();
	Settings.ReadOnlyConnection = AggregateB.Get();
	Settings.ReadOnlyValue = 0.4375f;

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[1];
	Expected.Metallic = FStackFunctions::LayerIds[0];
	Expected.Specular = 0.4375f;
	TestStackTranslation(*this, Stack, true, Expected, Settings);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackReadOnlyOmittedByLayerTest,
	"Engine.Materials.LayerStack.ReadOnlyOmittedByLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackReadOnlyOmittedByLayerTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	// Layers and blends without a read-only input translate as they do under a node without the pin: Blend0(Layer0, Layer1).
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack({ Functions.Layer(0), Functions.Layer(1) }, { Functions.Blend(0) });

	FLayersNodeSettings Settings;
	Settings.ReadOnlyAggregate = AggregateB.Get();
	Settings.ReadOnlyConnection = AggregateB.Get();
	Settings.ReadOnlyValue = 0.3125f;

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[1];
	Expected.Metallic = FStackFunctions::LayerIds[0];
	Expected.Specular = FStackFunctions::BlendIds[0];
	TestStackTranslation(*this, Stack, true, Expected);
	TestStackTranslation(*this, Stack, true, Expected, Settings);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackReadOnlyBeforePayloadPinTest,
	"Engine.Materials.LayerStack.ReadOnlyBeforePayloadPin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackReadOnlyBeforePayloadPinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	// The Input pin goes to the first input that is not read-only, here the second one, which passes Metallic through.
	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(FStackFunctions::LayerIds[0]);
	AddAggregateInput(*Layer, TEXT("ReadOnly"), AggregateB.Get(), EBlendInputRelevance::ReadOnly, 0);
	UMaterialExpressionBreakMaterialAttributes* Payload = AddBlendInput(*Layer, TEXT("Payload"), EBlendInputRelevance::General, 1);
	UMaterialExpressionMakeMaterialAttributes* Make = FindMakeAttributes(*this, *Layer);
	if (!Make)
	{
		return false;
	}
	Make->Metallic.Connect(BreakOutputMetallic, Payload);
	const FMaterialLayersFunctions Stack = MakeStack({ Layer.Get() }, {});

	FLayersNodeSettings Settings;
	Settings.ReadOnlyAggregate = AggregateB.Get();
	Settings.ReadOnlyConnection = AggregateB.Get();
	Settings.ReadOnlyValue = 0.3125f;
	Settings.InputMetallic = 0.5625f;

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[0];
	Expected.Metallic = 0.5625f;
	TestStackTranslation(*this, Stack, true, Expected, Settings);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackReadOnlyUnconnectedIsErrorTest,
	"Engine.Materials.LayerStack.ReadOnlyUnconnectedIsError",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackReadOnlyUnconnectedIsErrorTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialFunction> Reader = CreateReaderLayer(*this, AggregateB.Get());
	const FMaterialLayersFunctions Stack = MakeStack({ Reader.Get() }, {});

	FLayersNodeSettings Settings;
	Settings.ReadOnlyAggregate = AggregateB.Get();
	TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(Stack, true, Settings);

	TArray<FString> Errors;
	const FString Source = TranslateMaterialSource(*Material, Errors);

	bool bHasUnconnectedError = false;
	for (FString const& Error : Errors)
	{
		AddInfo(FString::Printf(TEXT("New translator error: %s"), *Error));
		bHasUnconnectedError |= Error.Contains(TEXT("the ReadOnly pin of the layers node is not connected"));
	}
	TestTrue(TEXT("New translator: translation fails"), Source.IsEmpty());
	TestTrue(TEXT("New translator: the unconnected ReadOnly pin is reported"), bHasUnconnectedError);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackMismatchErrorNamesLayerTest,
	"Engine.Materials.LayerStack.MismatchErrorNamesLayer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackMismatchErrorNamesLayerTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	// Validation also logs the mismatch as a warning
	AddExpectedError(TEXT("LayerValidation:Layer 0"), EAutomationExpectedErrorFlags::Contains, 0);

	TStrongObjectPtr<UMaterialAggregate> AggregateB = CreateTestAggregate(TEXT("B"));
	TStrongObjectPtr<UMaterialAggregate> AggregateC = CreateTestAggregate(TEXT("C"));
	TStrongObjectPtr<UMaterialFunction> Layer = CreateLayer(0.5f);
	AddAggregateInput(*Layer, TEXT("ReadOnly"), AggregateC.Get(), EBlendInputRelevance::ReadOnly, 0);
	const FMaterialLayersFunctions Stack = MakeStack({ Layer.Get() }, {});

	FLayersNodeSettings Settings;
	Settings.ReadOnlyAggregate = AggregateB.Get();
	Settings.ReadOnlyConnection = AggregateB.Get();
	TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(Stack, true, Settings);

	TArray<FString> Errors;
	const FString Source = TranslateMaterialSource(*Material, Errors);

	const FString LayerName = Layer->GetName();
	bool bHasLayerNamed = false;
	for (FString const& Error : Errors)
	{
		AddInfo(FString::Printf(TEXT("New translator error: %s"), *Error));
		bHasLayerNamed |= Error.Contains(LayerName);
	}
	TestTrue(TEXT("New translator: translation fails"), Source.IsEmpty());
	TestTrue(FString::Printf(TEXT("New translator: an error names the layer %s"), *LayerName), bHasLayerNamed);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackUserPayloadAggregateStackTest,
	"Engine.Materials.LayerStack.UserPayloadAggregateStack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackUserPayloadAggregateStackTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	// Blend0(Layer0, Layer1) over A returns Top - Bottom, the blend inputs are Aggregate typed.
	constexpr float BottomValue = 0.25f;
	constexpr float TopValue = 0.625f;
	TStrongObjectPtr<UMaterialAggregate> AggregateA = CreateTestAggregate(TEXT("A"));
	TStrongObjectPtr<UMaterialFunction> Layer0 = CreatePayloadLayer(AggregateA.Get(), BottomValue);
	TStrongObjectPtr<UMaterialFunction> Layer1 = CreatePayloadLayer(AggregateA.Get(), TopValue);

	FLayersNodeSettings Settings;
	Settings.PayloadAggregate = AggregateA.Get();
	Settings.bUnpackPayloadIntoRoughness = true;

	TStrongObjectPtr<UMaterialFunction> TaggedBlend = CreatePayloadBlend(AggregateA.Get(), true);
	TestPayloadRoughness(*this, TEXT("Blend with Bottom and Top tags"), MakeStack({ Layer0.Get(), Layer1.Get() }, { TaggedBlend.Get() }), Settings, TopValue - BottomValue);

	TStrongObjectPtr<UMaterialFunction> UntaggedBlend = CreatePayloadBlend(AggregateA.Get(), false);
	TestPayloadRoughness(*this, TEXT("Blend with untagged inputs"), MakeStack({ Layer0.Get(), Layer1.Get() }, { UntaggedBlend.Get() }), Settings, TopValue - BottomValue);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackUserPayloadPassThroughTest,
	"Engine.Materials.LayerStack.UserPayloadPassThrough",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackUserPayloadPassThroughTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	// With nothing on the Input pin the node returns the attribute defaults of the payload aggregate.
	constexpr float AttributeDefault = 0.8125f;
	TStrongObjectPtr<UMaterialAggregate> AggregateA = CreateTestAggregate(TEXT("A"));
	AggregateA->Attributes[0].DefaultValue = FVector4f(AttributeDefault, 0.0f, 0.0f, 0.0f);
	const FMaterialLayersFunctions Stack = MakeStack({ nullptr }, {});

	FLayersNodeSettings Settings;
	Settings.PayloadAggregate = AggregateA.Get();
	Settings.bUnpackPayloadIntoRoughness = true;
	TestPayloadRoughness(*this, TEXT("No active layers, Input unconnected"), Stack, Settings, AttributeDefault);

	Settings.InputPayloadValue = 0.6875f;
	TestPayloadRoughness(*this, TEXT("No active layers"), Stack, Settings, 0.6875f);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackInstanceLayerFirstInputNotAttributesTest,
	"Engine.Materials.LayerStack.InstanceLayerFirstInputNotAttributes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackInstanceLayerFirstInputNotAttributesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A function instance layer whose first input is a Scalar, ahead of a MaterialAttributes input passing Metallic through.
	// The Input pin keeps going to the first input on both translators.
	TStrongObjectPtr<UMaterialFunction> Base = CreateLayer(FStackFunctions::LayerIds[0]);
	UMaterialExpressionFunctionInput* Scalar = MaterialLayerStackTests::AddFunctionExpression<UMaterialExpressionFunctionInput>(*Base);
	Scalar->InputName = TEXT("Scalar");
	Scalar->InputType = FunctionInput_Scalar;
	Scalar->SortPriority = 0;
	Scalar->ConditionallyGenerateId(true);
	UMaterialExpressionBreakMaterialAttributes* Payload = AddBlendInput(*Base, TEXT("Payload"), EBlendInputRelevance::General, 1);
	CastChecked<UMaterialExpressionFunctionInput>(Payload->MaterialAttributes.Expression)->bUsePreviewValueAsDefault = true;
	UMaterialExpressionMakeMaterialAttributes* Make = FindMakeAttributes(*this, *Base);
	if (!Make)
	{
		return false;
	}
	Make->Metallic.Connect(BreakOutputMetallic, Payload);

	TStrongObjectPtr<UMaterialFunctionInstance> Instance(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
	Instance->SetParent(Base.Get());
	const FMaterialLayersFunctions Stack = MakeStack({ Instance.Get() }, {});

	FLayersNodeSettings Settings;
	Settings.InputMetallic = 0.5625f;

	// The Scalar input takes the Input pin, so the Input Metallic never reaches the MaterialAttributes input.
	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[0];
	Expected.Metallic = DefaultMetallic;
	for (const bool bUseNewTranslator : { false, true })
	{
		if (bUseNewTranslator && SkipWithoutNewTranslator(*this))
		{
			continue;
		}
		TestStackTranslation(*this, Stack, bUseNewTranslator, Expected, Settings);
	}
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackNoCallExpressionsTest,
	"Engine.Materials.LayerStack.NoCallExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackNoCallExpressionsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack(
		{ Functions.Layer(0), Functions.Layer(1), Functions.Layer(2) },
		{ Functions.Blend(0), Functions.Blend(1) });
	TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(Stack, true);

	// Updating the cached expression data rebuilds the layer graph of the legacy translator, which is made of function
	// call expressions, so it is done before the existing ones are recorded.
	Material->UpdateCachedExpressionData();
	const TSet<const UMaterialExpressionMaterialFunctionCall*> CallsBefore = FindFunctionCallExpressions();

	TArray<FString> Errors;
	const FString Source = TranslateUpdatedMaterialSource(*Material, Errors);
	const int32 NumCallsCreated = CountNewFunctionCallExpressions(CallsBefore);

	for (FString const& Error : Errors)
	{
		AddError(Error);
	}
	TestFalse(TEXT("The stack translates"), Source.IsEmpty());
	TestEqual(TEXT("Function call expressions created by the translation"), NumCallsCreated, 0);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackCopyDefaultsTest,
	"Engine.Materials.LayerStack.CopyUniformParametersDefaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackCopyDefaultsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;
	if (!FApp::CanEverRender() || !AllowShaderCompiling())
	{
		AddInfo(TEXT("Compiled layer defaults require a rendering RHI and shader compilation."));
		return true;
	}

	const FName Name(TEXT("LayerRoughness"));
	const TStrongObjectPtr<UMaterialFunction> Layer = CreateParameterLayer(Name, 0.5f);
	const TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(MakeStack({ Layer.Get() }, {}), true);
	Material->PostEditChange();
	Material->FinishPendingShaderMaps();
	const FMaterialResource* Resource = Material->GetMaterialResource(GMaxRHIShaderPlatform);
	UTEST_NOT_NULL(TEXT("Compiled material resource"), Resource);
	bool bHasLayerDefault = false;
	for (const FMaterialNumericParameterInfo& Parameter : Resource->GetUniformNumericParameterExpressions())
	{
		bHasLayerDefault |= Parameter.ParameterInfo.GetName() == Name
			&& Parameter.ParameterInfo.Association == EMaterialParameterAssociation::LayerParameter;
	}
	UTEST_TRUE(TEXT("The compiled uniform is scoped to a layer"), bHasLayerDefault);

	TStrongObjectPtr<UMaterialInstanceConstant> Source(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
	Source->Parent = Material.Get();
	Source->UpdateCachedData();
	TStrongObjectPtr<UMaterialInstanceDynamic> Target(UMaterialInstanceDynamic::Create(Source.Get(), GetTransientPackage()));
	UTEST_EQUAL(TEXT("The target has a complete link"), Target->GetCachedInstanceData().ParentLayerIndexRemap.Num(), 1);
	UTEST_EQUAL(TEXT("Background is linked"), Target->GetCachedInstanceData().ParentLayerIndexRemap[0], 0);
	const FMaterialParameterInfo Global(Name);
	const FMaterialParameterInfo Scoped(Name, EMaterialParameterAssociation::LayerParameter, 0);
	const auto CheckCopy = [this, &Source, &Target, &Global, &Scoped](float Expected)
	{
		Target->CopyMaterialUniformParameters(Source.Get());
		const FScalarParameterValue* Value = Target->ScalarParameterValues.FindByPredicate(
			[&Global](const FScalarParameterValue& Candidate) { return Candidate.ParameterInfo == Global; });
		if (TestNotNull(TEXT("Layer default is still seeded by name"), Value))
		{
			TestEqual(TEXT("Historical default or last override"), Value->ParameterValue, Expected);
		}
		TestFalse(TEXT("No extra scoped override"), Target->ScalarParameterValues.ContainsByPredicate(
			[&Scoped](const FScalarParameterValue& Candidate) { return Candidate.ParameterInfo == Scoped; }));
	};
	CheckCopy(0.5f);
	Source->GetPartial<FMaterialInstanceConstantBuildData>().SetScalarParameterValueEditorOnly(Scoped, 0.75f);
	CheckCopy(0.75f);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackSharedFunctionTest,
	"Engine.Materials.LayerStack.SharedFunction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackSharedFunctionTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	// The same function in two layers builds once per layer, so its parameter is one parameter of each layer.
	const FName ParameterName(TEXT("LayerRoughness"));
	const TStrongObjectPtr<UMaterialFunction> Layer = CreateParameterLayer(ParameterName, 0.5f);
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack({ Layer.Get(), Layer.Get() }, { Functions.Blend(0) });
	TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(Stack, true);
	Material->UpdateCachedExpressionData();

	TArray<FString> Errors;
	FMaterialCompilationOutput CompilationOutput;
	const FString Source = TranslateUpdatedMaterialSource(*Material, Errors, &CompilationOutput);
	for (FString const& Error : Errors)
	{
		AddError(Error);
	}
	if (!TestFalse(TEXT("The stack translates"), Source.IsEmpty()))
	{
		return false;
	}

	// Parameters with other names are not the function's: the editor adds its own to every material.
	int32 NumLayerParameters[2] = { 0, 0 };
	int32 NumParametersOutsideLayers = 0;
	const FMaterialUniformView Uniforms(CompilationOutput);
	for (const FMaterialNumericParameterInfo& Parameter : Uniforms.GetNumericParameters())
	{
		if (Parameter.ParameterInfo.GetName() != ParameterName)
		{
			continue;
		}
		const int32 LayerIndex = Parameter.ParameterInfo.Index;
		if (Parameter.ParameterInfo.Association == EMaterialParameterAssociation::LayerParameter && LayerIndex >= 0 && LayerIndex < 2)
		{
			++NumLayerParameters[LayerIndex];
		}
		else
		{
			++NumParametersOutsideLayers;
		}
	}
	TestEqual(TEXT("Parameters of the function owned by layer 0"), NumLayerParameters[0], 1);
	TestEqual(TEXT("Parameters of the function owned by layer 1"), NumLayerParameters[1], 1);
	TestEqual(TEXT("Parameters of the function owned by neither layer"), NumParametersOutsideLayers, 0);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackNestedFunctionCallTest,
	"Engine.Materials.LayerStack.NestedFunctionCall",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackNestedFunctionCallTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A layer that passes its roughness through a call of another function: the input of the called function reads the
	// value the call gives it, not its default, with the call built inside the layer.
	const TStrongObjectPtr<UMaterialFunction> PassThrough = CreatePassThroughFunction(0.9375f);
	const TStrongObjectPtr<UMaterialFunction> Layer = CreateCallingLayer(*PassThrough, FStackFunctions::LayerIds[1]);
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack({ Functions.Layer(0), Layer.Get() }, { Functions.Blend(0) });

	FExpectedAttributes Expected;
	Expected.Roughness = FStackFunctions::LayerIds[1];
	Expected.Metallic = FStackFunctions::LayerIds[0];
	Expected.Specular = FStackFunctions::BlendIds[0];
	TestStack(*this, Stack, Expected);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackStaleNestedCallTest,
	"Engine.Materials.LayerStack.StaleNestedCall",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackStaleNestedCallTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	const TStrongObjectPtr<UMaterialFunction> PassThrough = CreatePassThroughFunction(0.9375f);
	const TStrongObjectPtr<UMaterialFunction> Layer = CreateCallingLayer(*PassThrough, FStackFunctions::LayerIds[1]);
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack({ Functions.Layer(0), Layer.Get() }, { Functions.Blend(0) });
	TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(Stack, true);
	Material->UpdateCachedExpressionData();

	UMaterialExpressionMaterialFunctionCall* Call = nullptr;
	for (UMaterialExpression* Expression : Layer->GetExpressions())
	{
		if (UMaterialExpressionMaterialFunctionCall* LayerCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
		{
			Call = LayerCall;
		}
	}
	UTEST_NOT_NULL(TEXT("The layer calls a function"), Call);

	// The called function gains an input after the call was made and the cached expression data updated, which leaves
	// the call in the layer out of date: nothing but the translation refreshes it.
	UMaterialExpressionFunctionInput* Extra = AddFunctionExpression<UMaterialExpressionFunctionInput>(*PassThrough);
	Extra->InputName = TEXT("Extra");
	Extra->InputType = FunctionInput_Scalar;
	Extra->bUsePreviewValueAsDefault = true;
	Extra->ConditionallyGenerateId(true);
	TestEqual(TEXT("Inputs of the call before the translation"), Call->FunctionInputs.Num(), 1);

	TArray<FString> Errors;
	const FString Source = TranslateUpdatedMaterialSource(*Material, Errors);
	for (FString const& Error : Errors)
	{
		AddError(Error);
	}
	TestFalse(TEXT("The stack translates"), Source.IsEmpty());
	TestEqual(TEXT("Inputs of the call after the translation"), Call->FunctionInputs.Num(), 2);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackInsideFunctionIsRejectedTest,
	"Engine.Materials.LayerStack.InsideFunctionIsRejected",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackInsideFunctionIsRejectedTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	// A material function holding the layers expression, whose Input pin is the function's own input.
	const FStackFunctions Functions;
	const FMaterialLayersFunctions Stack = MakeStack({ Functions.Layer(0) }, {});

	TStrongObjectPtr<UMaterialFunction> Wrapper(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionFunctionInput* Base = AddFunctionExpression<UMaterialExpressionFunctionInput>(*Wrapper);
	Base->InputName = TEXT("Base");
	Base->InputType = FunctionInput_MaterialAttributes;
	Base->bUsePreviewValueAsDefault = true;
	Base->ConditionallyGenerateId(true);
	UMaterialExpressionMaterialAttributeLayers* Layers = AddFunctionExpression<UMaterialExpressionMaterialAttributeLayers>(*Wrapper);
	Layers->DefaultLayers = Stack;
	Layers->Input.Connect(0, Base);
	Layers->RebuildLayerGraph(false);
	UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Wrapper);
	Output->OutputName = TEXT("Result");
	Output->A.Connect(0, Layers);
	Output->ConditionallyGenerateId(true);

	// Both translators refuse a material that calls the function.
	for (const bool bUseNewTranslator : { false, true })
	{
		if (bUseNewTranslator && SkipWithoutNewTranslator(*this))
		{
			continue;
		}
		TCHAR const* Translator = bUseNewTranslator ? TEXT("New") : TEXT("Legacy");

		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = bUseNewTranslator ? EMaterialTranslatorProfile::Compatibility : EMaterialTranslatorProfile::Legacy;
		Material->bUseMaterialAttributes = true;

		UMaterialExpressionMakeMaterialAttributes* Make = AddMaterialExpression<UMaterialExpressionMakeMaterialAttributes>(*Material);
		UMaterialExpressionMaterialFunctionCall* Call = AddMaterialExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
		Call->SetMaterialFunction(Wrapper.Get());
		Call->FunctionInputs[0].Input.Connect(0, Make);
		Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, Call);

		TArray<FString> Errors;
		const FString Source = TranslateMaterialSource(*Material, Errors);

		bool bHasFunctionError = false;
		for (FString const& Error : Errors)
		{
			AddInfo(FString::Printf(TEXT("%s translator error: %s"), Translator, *Error));
			bHasFunctionError |= Error.Contains(TEXT("Layer expressions cannot be used within a material function"));
		}
		TestTrue(FString::Printf(TEXT("%s translator: translation fails"), Translator), Source.IsEmpty());
		TestTrue(FString::Printf(TEXT("%s translator: the error says layers cannot be used within a function"), Translator), bHasFunctionError);
	}
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerStackInstancedFeedbackTest,
	"Engine.Materials.LayerStack.InstancedFeedback",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerStackInstancedFeedbackTest::RunTest(const FString& Parameters)
{
	using namespace MaterialLayerStackTests;

	if (SkipWithoutNewTranslator(*this))
	{
		return true;
	}

	// The stack a static parameter set overrides is fed back to the resource the material has for the platform, which the
	// editor displays it from.
	const FStackFunctions Functions;
	const FMaterialLayersFunctions DefaultStack = MakeStack({ Functions.Layer(0), Functions.Layer(1) }, { Functions.Blend(0) });
	const FMaterialLayersFunctions OverrideStack = MakeStack({ Functions.Layer(0), Functions.Layer(2) }, { Functions.Blend(1) });

	const TStrongObjectPtr<UMaterial> Material = CreateLayeredMaterial(DefaultStack, true);
	Material->PostEditChange();

	const FMaterialResource* DisplayedResource = Material->GetMaterialResource(GMaxRHIShaderPlatform);
	UTEST_NOT_NULL(TEXT("The material has a resource for the platform"), DisplayedResource);
	UTEST_FALSE(TEXT("The resource does not have the overridden layers before the translation"), DisplayedResource->GetMaterialLayers()->Layers == OverrideStack.Layers);

	FMaterialResource Resource;
	Resource.SetMaterial(Material.Get(), nullptr, GMaxRHIShaderPlatform, EMaterialQualityLevel::High);

	FStaticParameterSet StaticParameters;
	Resource.GetStaticParameterSet(StaticParameters);
	StaticParameters.bHasMaterialLayers = true;
	StaticParameters.MaterialLayers = OverrideStack.GetRuntime();
	StaticParameters.EditorOnly.MaterialLayers = OverrideStack.EditorOnly;

	FMaterialShaderMapId ShaderMapId;
	Resource.BuildShaderMapId(ShaderMapId, nullptr);

	TArray<FString> Errors;
	FTranslateMaterialParams Params;
	Params.Material = &Resource;
	Params.FeatureLevel = GetMaxSupportedFeatureLevel(Resource.GetShaderPlatform());
	Params.QualityLevel = Resource.GetQualityLevel();
	Params.StaticParameters = &StaticParameters;
	Params.ShaderMapId = &ShaderMapId;
	Params.OutCompileErrors = &Errors;
	Params.bForceDisableTranslationDDC = true;

	FMaterialCompilationOutput CompilationOutput;
	TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
	const bool bTranslated = MaterialTranslation::TranslateMaterialToHLSL(Params, CompilationOutput, MaterialEnvironment) == MaterialTranslation::EMaterialTranslationResult::Succeeded;
	for (FString const& Error : Errors)
	{
		AddInfo(FString::Printf(TEXT("Translation error: %s"), *Error));
	}
	UTEST_TRUE(TEXT("The translation with the overridden stack succeeds"), bTranslated);

	TestTrue(TEXT("The resource has the overridden layers"), DisplayedResource->GetMaterialLayers()->Layers == OverrideStack.Layers);
	TestTrue(TEXT("The resource has the overridden blends"), DisplayedResource->GetMaterialLayers()->Blends == OverrideStack.Blends);
	return !HasAnyErrors();
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
