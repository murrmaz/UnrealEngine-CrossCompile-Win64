// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The material attribute layers expression and the removed layer stack expression. The legacy translation of material
// attribute layers is in Engine, in an override of FMaterialExpressionTranslation.

#if WITH_EDITOR

#include "Algo/Count.h"
#include "MaterialCachedData.h"
#include "MaterialExpressionIO.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialFunctionInterfaceUtils.h"
#include "Materials/MaterialLayerSignature.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "MaterialShared.h"
#include "MIR/MIREmitter.h"
#include "Misc/StringBuilder.h"
#include "StaticParameterSet.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

using MIR::FValueRef;

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionMaterialAttributeLayers
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionMaterialAttributeLayers::UMaterialExpressionMaterialAttributeLayers(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	DefaultLayers.AddDefaultBackgroundLayer();

	CachedInputs.Empty();
	CachedInputs.Push(&Input);
}

void UMaterialExpressionMaterialAttributeLayers::PostLoad()
{
	Super::PostLoad();

	for (UMaterialFunctionInterface* Layer : DefaultLayers.Layers)
	{
		if (Layer)
		{
			Layer->ConditionalPostLoad();
		}
	}

	for (UMaterialFunctionInterface* Blend : DefaultLayers.Blends)
	{
		if (Blend)
		{
			Blend->ConditionalPostLoad();
		}
	}

	RebuildLayerGraph(false);
}

void UMaterialExpressionMaterialAttributeLayers::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	RebuildLayerGraph(false);

	// The aggregates decide the pin types and whether the ReadOnly pin exists
	const FName MemberPropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, PayloadAggregate) &&
		MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, ReadOnlyAggregate))
	{
		return;
	}

	// The graph only syncs inputs that have a pin, so the hidden ReadOnly pin would keep its link after the source is deleted.
	// The property edit transaction already holds this node, so undo restores the link.
	if (MemberPropertyName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, ReadOnlyAggregate) && !ReadOnlyAggregate)
	{
		Modify();
		ReadOnly.Expression = nullptr;
		ReadOnly.OutputIndex = 0;
	}

	UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
}

UE::MaterialLayers::FLayerSignature UMaterialExpressionMaterialAttributeLayers::GetSignature() const
{
	UE::MaterialLayers::FLayerSignature Signature;
	Signature.Payload = PayloadAggregate;
	Signature.ReadOnly = ReadOnlyAggregate;
	return Signature;
}

bool UMaterialExpressionMaterialAttributeLayers::IsReadOnlyInputActive() const
{
	return ReadOnlyAggregate && ReadOnly.GetTracedInput().Expression;
}

UMaterialExpressionMaterialAttributeLayers* UMaterialExpressionMaterialAttributeLayers::FindInMaterial(UMaterialInterface const* InMaterial)
{
	UMaterial const* BaseMaterial = InMaterial ? InMaterial->GetMaterial() : nullptr;
	if (!BaseMaterial)
	{
		return nullptr;
	}

	for (UMaterialExpression* Expression : BaseMaterial->GetPartial<FMaterialBuildData>().GetExpressions())
	{
		if (UMaterialExpressionMaterialAttributeLayers* LayersExpression = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression))
		{
			return LayersExpression;
		}
	}
	return nullptr;
}

void UMaterialExpressionMaterialAttributeLayers::RebuildLayerGraph(bool bReportErrors)
{
	{
		const TArray<UMaterialFunctionInterface*>& Layers = GetLayers();
		const TArray<UMaterialFunctionInterface*>& Blends = GetBlends();
		const TArray<bool>& LayerStates = GetLayerStates();

		// Pre-populate callers, we maintain these transient objects to avoid
		// heavy UObject recreation as the graphs are frequently rebuilt
		while (LayerCallers.Num() < Layers.Num())
		{
			LayerCallers.Add(NewObject<UMaterialExpressionMaterialFunctionCall>(GetTransientPackage()));
		}
		while (BlendCallers.Num() < Blends.Num())
		{
			BlendCallers.Add(NewObject<UMaterialExpressionMaterialFunctionCall>(GetTransientPackage()));
		}

		// Reset graph connectivity
		bIsLayerGraphBuilt = false;
		NumActiveLayerCallers = 0;
		NumActiveBlendCallers = 0;

		if (ValidateLayerConfiguration(nullptr, bReportErrors))
		{
			// Initialize layer function callers
			for (int32 LayerIndex = 0; LayerIndex < Layers.Num(); ++LayerIndex)
			{
				if (Layers[LayerIndex] && LayerStates[LayerIndex])
				{
					int32 CallerIndex = NumActiveLayerCallers;
					LayerCallers[CallerIndex]->MaterialFunction = Layers[LayerIndex];
					LayerCallers[CallerIndex]->FunctionParameterInfo.Association = EMaterialParameterAssociation::LayerParameter;
					LayerCallers[CallerIndex]->FunctionParameterInfo.Index = LayerIndex;
					++NumActiveLayerCallers;

					Layers[LayerIndex]->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(LayerCallers[CallerIndex]->FunctionInputs, LayerCallers[CallerIndex]->FunctionOutputs);
					for (FFunctionExpressionOutput& FunctionOutput : LayerCallers[CallerIndex]->FunctionOutputs)
					{
						LayerCallers[CallerIndex]->Outputs.Add(FunctionOutput.Output);
					}

					// Optional: Single material attributes input, the base input to the stack
					if (LayerCallers[CallerIndex]->FunctionInputs.Num() > 0)
					{
						if (Input.GetTracedInput().Expression)
						{
							LayerCallers[CallerIndex]->FunctionInputs[0].Input = Input;
						}
					}

					// Recursively run through internal functions to allow connection of inputs/outputs
					LayerCallers[CallerIndex]->UpdateFromFunctionResource();
				}
			}

			for (int32 BlendIndex = 0; BlendIndex < Blends.Num(); ++BlendIndex)
			{
				const int32 LayerIndex = BlendIndex + 1;
				if (Layers[LayerIndex] && LayerStates[LayerIndex])
				{
					int32 CallerIndex = NumActiveBlendCallers;
					++NumActiveBlendCallers;

					if (Blends[BlendIndex])
					{
						BlendCallers[CallerIndex]->MaterialFunction = Blends[BlendIndex];
						BlendCallers[CallerIndex]->FunctionParameterInfo.Association = EMaterialParameterAssociation::BlendParameter;
						BlendCallers[CallerIndex]->FunctionParameterInfo.Index = BlendIndex;

						Blends[BlendIndex]->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(BlendCallers[CallerIndex]->FunctionInputs, BlendCallers[CallerIndex]->FunctionOutputs);
						for (FFunctionExpressionOutput& FunctionOutput : BlendCallers[CallerIndex]->FunctionOutputs)
						{
							BlendCallers[CallerIndex]->Outputs.Add(FunctionOutput.Output);
						}

						// Recursively run through internal functions to allow connection of inputs/ouputs
						BlendCallers[CallerIndex]->UpdateFromFunctionResource();
					}
					else
					{
						// Empty entries for opaque layers
						BlendCallers[CallerIndex]->MaterialFunction = nullptr;
					}
				}
			}

			// Empty out unused callers
			for (int32 CallerIndex = NumActiveLayerCallers; CallerIndex < LayerCallers.Num(); ++CallerIndex)
			{
				LayerCallers[CallerIndex]->MaterialFunction = nullptr;
			}

			for (int32 CallerIndex = NumActiveBlendCallers; CallerIndex < BlendCallers.Num(); ++CallerIndex)
			{
				BlendCallers[CallerIndex]->MaterialFunction = nullptr;
			}

			// Assemble function chain so each layer blends with the previous
			if (NumActiveLayerCallers >= 2 && NumActiveBlendCallers >= 1)
			{
				if (BlendCallers[0]->MaterialFunction)
				{
					FBlendCallerMAInputs Slots = ResolveBlendCallerMAInputs(BlendCallers[0]);
					if (Slots.Bottom) { Slots.Bottom->Input.Connect(0, LayerCallers[0]); }
					if (Slots.Top) { Slots.Top->Input.Connect(0, LayerCallers[1]); }
				}

				for (int32 LayerIndex = 2; LayerIndex < NumActiveLayerCallers; ++LayerIndex)
				{
					if (BlendCallers[LayerIndex - 1]->MaterialFunction)
					{
						// Active blend input is previous blend or direct layer if previous is opaque
						UMaterialExpressionMaterialFunctionCall* BlendInput = BlendCallers[LayerIndex - 2];
						BlendInput = BlendInput->MaterialFunction ? BlendInput : ToRawPtr(LayerCallers[LayerIndex - 1]);

						FBlendCallerMAInputs Slots = ResolveBlendCallerMAInputs(BlendCallers[LayerIndex - 1]);
						if (Slots.Bottom) { Slots.Bottom->Input.Connect(0, BlendInput); }
						if (Slots.Top) { Slots.Top->Input.Connect(0, LayerCallers[LayerIndex]); }
					}
				}
			}
			bIsLayerGraphBuilt = true;
		}
	}

	if (!bIsLayerGraphBuilt && bReportErrors)
	{
		UE_LOGF(LogMaterial, Warning, "Failed to build layer graph for %ls.", Material ? *(Material->GetName()) : TEXT("Unknown"));
	}
}

void UMaterialExpressionMaterialAttributeLayers::OverrideLayerGraph(const FMaterialLayersFunctions* OverrideLayers)
{
	if (ParamLayers != OverrideLayers)
	{
		ParamLayers = OverrideLayers;
		RebuildLayerGraph(false);
	}
}

void UMaterialExpressionMaterialAttributeLayers::LogError(FMaterialCompiler* Compiler, const TCHAR* Format, ...)
{
	TStringBuilder<256> Builder;
	Builder.Append(TEXT("LayerValidation:"));
	va_list Args;
	va_start(Args, Format);
	const TCHAR* ErrorMsg = *Builder.AppendV(Format, Args);
	va_end(Args);

	if (Compiler)
	{
		UE::Materials::GetMaterialBuildHost().MaterialCompiler_Error(*Compiler, ErrorMsg);
	}
	else
	{
		UE_LOGF(LogMaterial, Warning, "%ls", ErrorMsg);
	}
}

UMaterialExpressionMaterialAttributeLayers::FBlendCallerMAInputs UMaterialExpressionMaterialAttributeLayers::ResolveBlendCallerMAInputs(UMaterialExpressionMaterialFunctionCall* Blend)
{
	return Blend ? ResolveBlendCallerMAInputs(MakeArrayView(Blend->FunctionInputs)) : FBlendCallerMAInputs{};
}

UMaterialExpressionMaterialAttributeLayers::FBlendCallerMAInputs UMaterialExpressionMaterialAttributeLayers::ResolveBlendCallerMAInputs(TArrayView<FFunctionExpressionInput> BlendFunctionInputs)
{
	const UE::MaterialLayers::FBlendPayloadInputs Inputs = UE::MaterialLayers::ResolveBlendPayloadInputs(BlendFunctionInputs);
	FBlendCallerMAInputs Result;
	Result.Bottom = Inputs.Bottom;
	Result.Top = Inputs.Top;
	return Result;
}

bool UMaterialExpressionMaterialAttributeLayers::ValidateLayerConfiguration(FMaterialCompiler* Compiler, bool bReportErrors)
{
	return ValidateLayerConfiguration(ParamLayers ? *ParamLayers : DefaultLayers, Compiler, bReportErrors);
}

bool UMaterialExpressionMaterialAttributeLayers::ValidateLayerConfiguration(const FMaterialLayersFunctions& InLayers, FMaterialCompiler* Compiler, bool bReportErrors, TArray<FString>* OutErrors) const
{
#define COMPILER_OR_LOG_ERROR(Format, ...)				\
	if (bReportErrors)									\
	{													\
		LogError(Compiler, Format, ##__VA_ARGS__);		\
	}													\
	if (OutErrors)										\
	{													\
		OutErrors->Add(FString::Printf(Format, ##__VA_ARGS__));	\
	}

	const TArray<UMaterialFunctionInterface*>& Layers = InLayers.Layers;
	const TArray<UMaterialFunctionInterface*>& Blends = InLayers.Blends;
	const TArray<bool>& LayerStates = InLayers.EditorOnly.LayerStates;
	const UE::MaterialLayers::FLayerSignature Signature = GetSignature();

	// The read-only input is passed alongside the payload, it does not count towards the payload inputs
	auto CountPayloadInputs = [](UMaterialFunctionInterface* InFunction)
	{
		TArray<UMaterialExpressionFunctionInput*> InputExpressions;
		UE::MaterialBuild::GetAllExpressionsOfType<UMaterialExpressionFunctionInput>(*InFunction, InputExpressions, false);
		return Algo::CountIf(InputExpressions, [](UMaterialExpressionFunctionInput const* InInput)
		{
			return InInput->BlendInputRelevance != EBlendInputRelevance::ReadOnly;
		});
	};

	bool bIsValid = true;
	const int32 NumLayers = Layers.Num();
	const int32 NumBlends = Blends.Num();

	int32 NumActiveLayers = 0;
	int32 NumActiveBlends = 0;

	for (int32 LayerIndex = 0; LayerIndex < NumLayers; ++LayerIndex)
	{
		UMaterialFunctionInterface* Layer = Layers[LayerIndex];

		if (Layer)
		{
			UMaterialFunctionInterface* Parent = nullptr;
			if (Layer->GetMaterialFunctionUsage() != EMaterialFunctionUsage::MaterialLayer)
			{
				COMPILER_OR_LOG_ERROR(TEXT("Layer %i, %s, not set for layer usage."), LayerIndex, *Layer->GetName());
				bIsValid = false;
			}
			else if (Layer->GetParentFunction(Parent))
			{
				// Layer is an instance
				if (!Parent)
				{
					COMPILER_OR_LOG_ERROR(TEXT("Layer %i, %s, layer instance has no parent set."), LayerIndex, *Layer->GetName());
					bIsValid = false;
				}
			}
			else if (CountPayloadInputs(Layer) > AcceptableNumLayerMAInputs)
			{
				COMPILER_OR_LOG_ERROR(TEXT("Layer %i, %s, must have one MaterialAttributes input only."), LayerIndex, *Layer->GetName());
				bIsValid = false;
			}

			FText SignatureError;
			if (!UE::MaterialLayers::MatchesSignature(Layer, Signature, false, SignatureError))
			{
				COMPILER_OR_LOG_ERROR(TEXT("Layer %i, %s: %s"), LayerIndex, *Layer->GetName(), *SignatureError.ToString());
				bIsValid = false;
			}

			if (LayerStates[LayerIndex])
			{
				++NumActiveLayers;
			}
		}
	}

	for (int32 BlendIndex = 0; BlendIndex < NumBlends; ++BlendIndex)
	{
		UMaterialFunctionInterface* Blend = Blends[BlendIndex];

		if (Blend)
		{
			UMaterialFunctionInterface* Parent = nullptr;
			if (Blend->GetMaterialFunctionUsage() != EMaterialFunctionUsage::MaterialLayerBlend)
			{
				COMPILER_OR_LOG_ERROR(TEXT("Blend %i, %s, not set for layer blend usage."), BlendIndex, *Blend->GetName());
				bIsValid = false;
			}
			else if (Blend->GetParentFunction(Parent))
			{
				// Blend is an instance
				if (!Parent)
				{
					COMPILER_OR_LOG_ERROR(TEXT("Blend %i, %s, layer instance has no parent set."), BlendIndex, *Blend->GetName());
					bIsValid = false;
				}
			}
			else if (CountPayloadInputs(Blend) != AcceptableNumBlendMAInputs)
			{
				COMPILER_OR_LOG_ERROR(TEXT("Blend %i, %s, must have two MaterialAttributes inputs."), BlendIndex, *Blend->GetName());
				bIsValid = false;
			}

			FText SignatureError;
			if (!UE::MaterialLayers::MatchesSignature(Blend, Signature, true, SignatureError))
			{
				COMPILER_OR_LOG_ERROR(TEXT("Blend %i, %s: %s"), BlendIndex, *Blend->GetName(), *SignatureError.ToString());
				bIsValid = false;
			}
		}

		// Null blends signify an opaque layer so count as valid for the sake of graph validation
		if (Layers[BlendIndex+1] && LayerStates[BlendIndex+1])
		{
			++NumActiveBlends;
		}
	}

	bool bValidGraphLayout =
		(NumActiveLayers == 0 && NumActiveBlends == 0)		// Pass-through
		|| (NumActiveLayers == 1 && NumActiveBlends == 0)						// Single layer
		|| (NumActiveLayers >= 2 && NumActiveBlends == NumActiveLayers - 1);	// Blend graph

	if (!bValidGraphLayout)
	{
		COMPILER_OR_LOG_ERROR(TEXT("Invalid number of layers (%i) or blends (%i) assigned."), NumActiveLayers, NumActiveBlends);
		bIsValid = false;
	}

	return bIsValid;

#undef COMPILER_OR_LOG_ERROR
}

#if WITH_EDITORONLY_DATA
bool UMaterialExpressionMaterialAttributeLayers::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
	const TArray<UMaterialFunctionInterface*>& Layers = GetLayers();
	const TArray<UMaterialFunctionInterface*>& Blends = GetBlends();

	for (auto* Layer : Layers)
	{
		if (Layer)
		{
			if (!Layer->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(Predicate))
			{
				return false;
			}
			if (!Predicate(Layer))
			{
				return false;
			}
		}
	}

	for (auto* Blend : Blends)
	{
		if (Blend)
		{
			if (!Blend->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(Predicate))
			{
				return false;
			}
			if (!Predicate(Blend))
			{
				return false;
			}
		}
	}
	return true;
}

void UMaterialExpressionMaterialAttributeLayers::GetDependentFunctions(TArray<UMaterialFunctionInterface*>& DependentFunctions) const
{
	IterateDependentFunctions([&DependentFunctions](UMaterialFunctionInterface* MaterialFunction) -> bool
	{
		DependentFunctions.AddUnique(MaterialFunction);
		return true;
	});
}
#endif // WITH_EDITORONLY_DATA

void UMaterialExpressionMaterialAttributeLayers::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Material Attribute Layers"));
}

void UMaterialExpressionMaterialAttributeLayers::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	checkf(Analysis.GetAssociation() == GlobalParameter, TEXT("UMaterialExpressionMaterialAttributeLayers can't be nested"));
	FMaterialCachedExpressionData& Data = Analysis.GetData();
	// Only a single layers expression is allowed/expected...creating additional layer expression will cause a compile error
	if (!Data.bHasMaterialLayers)
	{
		const FMaterialLayersFunctions* LayerOverrides = Analysis.GetLayerOverrides();
		const FMaterialLayersFunctions& Layers = LayerOverrides ? *LayerOverrides : DefaultLayers;
		Analysis.AnalyzeLayerFunctions(Layers);

		// TODO(?) - Layers for MIs are currently duplicated here and in FStaticParameterSet
		Data.bHasMaterialLayers = true;
		Data.MaterialLayers = Layers.GetRuntime();
		Data.EditorOnlyData->MaterialLayers = Layers.EditorOnly;
		FMaterialLayersFunctions::Validate(Data.MaterialLayers, Data.EditorOnlyData->MaterialLayers);
		RebuildLayerGraph(false);
	}
}

void UMaterialExpressionMaterialAttributeLayers::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Evaluates the active material layer stack and outputs the merged attributes."), 40, OutToolTip);
}

FName UMaterialExpressionMaterialAttributeLayers::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 1)
	{
		return GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, ReadOnly);
	}
	return NAME_None;
}

FExpressionInput* UMaterialExpressionMaterialAttributeLayers::GetInput(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return &Input;
	}
	if (InputIndex == 1 && ReadOnlyAggregate)
	{
		return &ReadOnly;
	}
	return nullptr;
}

TArrayView<FExpressionInput*> UMaterialExpressionMaterialAttributeLayers::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Push(&Input);
	if (ReadOnlyAggregate)
	{
		CachedInputs.Push(&ReadOnly);
	}
	return CachedInputs;
}

EMaterialValueType UMaterialExpressionMaterialAttributeLayers::GetInputValueType(int32 InputIndex)
{
	// An aggregate pin has no material value type, as on aggregate function inputs
	if (InputIndex == 1 || PayloadAggregate)
	{
		return MCT_Unknown;
	}
	return MCT_MaterialAttributes;
}

EMaterialValueType UMaterialExpressionMaterialAttributeLayers::GetOutputValueType(int32 OutputIndex)
{
	if (PayloadAggregate)
	{
		return MCT_Unknown;
	}
	return Super::GetOutputValueType(OutputIndex);
}

bool UMaterialExpressionMaterialAttributeLayers::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return PayloadAggregate == nullptr;
}

// Present in the build user data once the layers expression of the material has been built, as only one is allowed.
struct FMaterialLayersTranslationState
{
};

// The scope an active layer or blend of a layer stack builds in.
struct FMaterialLayerScope
{
	// The inputs and outputs of the layer or blend function, as a call of it would list them.
	TArray<FFunctionExpressionInput> FunctionInputs;
	TArray<FFunctionExpressionOutput> FunctionOutputs;

	// What Declaration views. Inputs is parallel to FunctionInputs.
	TArray<FMaterialSubgraphInput> Inputs;
	TArray<FMaterialSubgraphOutputMapping> Outputs;

	FMaterialSubgraphDeclaration Declaration;
};

// Fills the scope of a layer or blend function: one input per function input, read by its function input expression and
// fed by nothing yet, and one output per function output.
static void InitializeMaterialLayerScope(FMaterialLayerScope& OutScope, UMaterialFunctionInterface* InFunction, EMaterialParameterAssociation InAssociation, int32 InIndex)
{
	InFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(OutScope.FunctionInputs, OutScope.FunctionOutputs);

	OutScope.Inputs.SetNum(OutScope.FunctionInputs.Num());
	for (int32 InputIndex = 0; InputIndex < OutScope.FunctionInputs.Num(); ++InputIndex)
	{
		OutScope.Inputs[InputIndex].Reader = OutScope.FunctionInputs[InputIndex].ExpressionInput.Get();
	}

	OutScope.Outputs.Reserve(OutScope.FunctionOutputs.Num());
	for (const FFunctionExpressionOutput& FunctionOutput : OutScope.FunctionOutputs)
	{
		// A function output expression has a single bypass output.
		OutScope.Outputs.Add({ FunctionOutput.ExpressionOutput.Get(), 0 });
	}

	// The parameter owner scopes the material parameters inside the function with {Name, LayerParameter/BlendParameter, Index}.
	OutScope.Declaration.Name = InFunction->GetFName();
	OutScope.Declaration.ParameterOwner.Association = InAssociation;
	OutScope.Declaration.ParameterOwner.Index = InIndex;
	OutScope.Declaration.Function = InFunction;
}

// Returns the input of InOutScope that feeds InFunctionInput, one of its function inputs.
static FMaterialSubgraphInput& GetMaterialLayerScopeInput(FMaterialLayerScope& InOutScope, const FFunctionExpressionInput* InFunctionInput)
{
	return InOutScope.Inputs[UE_PTRDIFF_TO_INT32(InFunctionInput - InOutScope.FunctionInputs.GetData())];
}

// Passes the ReadOnly pin to the read-only input of InOutScope, if it has one. Returns the error when it has one and the pin is not active, else null.
static MIR::FValueRef ConnectMaterialLayerReadOnlyInput(UMaterialExpressionMaterialAttributeLayers const& InSelf, FMaterialLayerScope& InOutScope, MIR::FEmitter& InOutEm)
{
	FFunctionExpressionInput* ReadOnlyInput = UE::MaterialLayers::FindReadOnlyInput(InOutScope.FunctionInputs);
	if (!ReadOnlyInput)
	{
		return {};
	}
	if (!InSelf.IsReadOnlyInputActive())
	{
		return InOutEm.Errorf(TEXT("MaterialAttributeLayers: %s declares a ReadOnly input, but the ReadOnly pin of the layers node is not connected."), *InOutScope.Declaration.Function->GetName());
	}
	GetMaterialLayerScopeInput(InOutScope, ReadOnlyInput).Connection = &InSelf.ReadOnly;
	return {};
}

// Feeds the Bottom and Top payload inputs of the blend scope InBlendScope from the first output of the scopes InBottomScope and InTopScope.
static void ConnectMaterialLayerBlendInputs(TArrayView<FMaterialLayerScope> InOutScopes, int32 InBlendScope, int32 InBottomScope, int32 InTopScope)
{
	FMaterialLayerScope& BlendScope = InOutScopes[InBlendScope];
	UMaterialExpressionMaterialAttributeLayers::FBlendCallerMAInputs Slots = UMaterialExpressionMaterialAttributeLayers::ResolveBlendCallerMAInputs(MakeArrayView(BlendScope.FunctionInputs));
	if (Slots.Bottom)
	{
		GetMaterialLayerScopeInput(BlendScope, Slots.Bottom).NestedScope = InBottomScope;
	}
	if (Slots.Top)
	{
		GetMaterialLayerScopeInput(BlendScope, Slots.Top).NestedScope = InTopScope;
	}
}

void UMaterialExpressionMaterialAttributeLayers::Build(FMaterialEmitter& Em)
{
	// The layer stack belongs to the material: inside a material function, the Input and ReadOnly pins would not read
	// what the function is called with.
	if (Em.GetSubgraphExpression() || Em.GetSubgraphFunction())
	{
		UE_MIR_ERROR(Em, TEXT("MaterialAttributeLayers: Layer expressions cannot be used within a material function."));
	}

	// Only one MaterialAttributeLayers expression is supported per material.
	if (Em.BuildUserData().Get<FMaterialLayersTranslationState>())
	{
		UE_MIR_ERROR(Em, TEXT("Material has more than one MaterialAttributeLayers expression. Only one is allowed."));
	}

	Em.BuildUserData().SetNew<FMaterialLayersTranslationState>();

	// Resolve effective layer stack: instance override from the static parameter set, else the expression's defaults.
	// When an override is present, also stash a copy keyed by FMaterialLayersFunctions for later feedback to FMaterialResource.
	const FStaticParameterSet* StaticParameters = Em.GetStaticParameterSet();
	const FMaterialLayersFunctions* EffectiveLayers = &DefaultLayers;
	{
		FMaterialLayersFunctions OverrideLayers;
		if (StaticParameters && StaticParameters->GetMaterialLayers(OverrideLayers))
		{
			EffectiveLayers = Em.BuildUserData().SetNew<FMaterialLayersFunctions>(MoveTemp(OverrideLayers));
		}
	}
	const TArray<bool>& LayerStates = EffectiveLayers->EditorOnly.LayerStates;

	TArray<FString> ValidationErrors;
	if (!ValidateLayerConfiguration(*EffectiveLayers, /*Compiler*/ nullptr, /*bReportErrors*/ true, &ValidationErrors))
	{
		UE_MIR_ERROR(Em, TEXT("MaterialAttributeLayers: %s"), ValidationErrors.IsEmpty() ? TEXT("invalid layer configuration.") : *ValidationErrors[0]);
	}

	// The scopes of the active layers and blends, nested in the scope of this expression.
	TArray<FMaterialLayerScope> Scopes;
	Scopes.Reserve(EffectiveLayers->Layers.Num() + EffectiveLayers->Blends.Num());

	// The scope of each active layer, as an index in Scopes.
	TArray<int32, TInlineAllocator<8>> LayerScopes;
	for (int32 LayerIndex = 0; LayerIndex < EffectiveLayers->Layers.Num(); ++LayerIndex)
	{
		if (!MaterialTranslation::IsMaterialLayerActive(EffectiveLayers->Layers, LayerStates, LayerIndex))
		{
			continue;
		}

		LayerScopes.Add(Scopes.Num());
		FMaterialLayerScope& Scope = Scopes.AddDefaulted_GetRef();
		InitializeMaterialLayerScope(Scope, EffectiveLayers->Layers[LayerIndex], EMaterialParameterAssociation::LayerParameter, LayerIndex);

		// Pass the layers expression Input pin to the layer's payload input (base material attributes).
		FFunctionExpressionInput* PayloadInput = UE::MaterialLayers::FindLayerPayloadInput(Scope.FunctionInputs);
		if (PayloadInput && Input.GetTracedInput().Expression)
		{
			GetMaterialLayerScopeInput(Scope, PayloadInput).Connection = &Input;
		}
		UE_MIR_CHECK(Em, ConnectMaterialLayerReadOnlyInput(*this, Scope, Em));
	}

	// The scope of the blend of each active layer above the first, INDEX_NONE for a null blend function (an opaque layer).
	TArray<int32, TInlineAllocator<8>> BlendScopes;
	for (int32 BlendIndex = 0; BlendIndex < EffectiveLayers->Blends.Num(); ++BlendIndex)
	{
		if (!MaterialTranslation::IsMaterialLayerActive(EffectiveLayers->Layers, LayerStates, BlendIndex + 1))
		{
			continue;
		}

		if (!EffectiveLayers->Blends[BlendIndex])
		{
			BlendScopes.Add(INDEX_NONE);
			continue;
		}

		BlendScopes.Add(Scopes.Num());
		FMaterialLayerScope& Scope = Scopes.AddDefaulted_GetRef();
		InitializeMaterialLayerScope(Scope, EffectiveLayers->Blends[BlendIndex], EMaterialParameterAssociation::BlendParameter, BlendIndex);
		UE_MIR_CHECK(Em, ConnectMaterialLayerReadOnlyInput(*this, Scope, Em));
	}

	// Connect blend inputs so each blend mixes (previous result, current layer).
	if (LayerScopes.Num() >= 2 && BlendScopes.Num() >= 1)
	{
		if (BlendScopes[0] != INDEX_NONE)
		{
			ConnectMaterialLayerBlendInputs(Scopes, BlendScopes[0], LayerScopes[0], LayerScopes[1]);
		}

		for (int32 LayerIndex = 2; LayerIndex < LayerScopes.Num(); ++LayerIndex)
		{
			const int32 CurrentBlend = BlendScopes[LayerIndex - 1];
			if (CurrentBlend == INDEX_NONE)
			{
				continue;
			}

			// Active blend input is previous blend, or the direct layer if previous was opaque.
			const int32 PrevBlend = BlendScopes[LayerIndex - 2];
			const int32 BlendInput = PrevBlend != INDEX_NONE ? PrevBlend : LayerScopes[LayerIndex - 1];
			ConnectMaterialLayerBlendInputs(Scopes, CurrentBlend, BlendInput, LayerScopes[LayerIndex]);
		}
	}

	// The top active layer decides the final material attributes: its blend when it has one,
	// else the layer itself, which is then opaque and hides every layer below it.
	int32 TerminalScope = INDEX_NONE;
	if (!BlendScopes.IsEmpty() && BlendScopes.Last() != INDEX_NONE)
	{
		TerminalScope = BlendScopes.Last();
	}
	else if (!LayerScopes.IsEmpty())
	{
		TerminalScope = LayerScopes.Last();
	}

	if (TerminalScope == INDEX_NONE)
	{
		// No active layers: pass through the Input pin.
		FValueRef InputValue = Em.TryInput(&Input);
		UE_MIR_CHECK(Em, InputValue);
		if (!PayloadAggregate)
		{
			Em.Output(0, InputValue ? InputValue : Em.DefaultMaterialAttributes());
			return;
		}

		FValueRef Error;
		MIR::FAggregate const* MIRPayloadAggregate = Em.DeclareMaterialAggregate(PayloadAggregate, Error);
		UE_MIR_CHECK(Em, Error);
		FValueRef OutputValue = InputValue ? Em.CheckIsAggregate(InputValue, MIRPayloadAggregate) : Em.Aggregate(MIRPayloadAggregate);
		UE_MIR_CHECK(Em, OutputValue);
		Em.Output(0, OutputValue);
		return;
	}

	if (Scopes[TerminalScope].Outputs.IsEmpty())
	{
		UE_MIR_ERROR(Em, TEXT("MaterialAttributeLayers: %s has no outputs."), *Scopes[TerminalScope].Declaration.Function->GetName());
	}

	TArray<FMaterialSubgraphDeclaration, TInlineAllocator<16>> NestedDeclarations;
	NestedDeclarations.Reserve(Scopes.Num());
	for (FMaterialLayerScope& Scope : Scopes)
	{
		Scope.Declaration.Inputs = Scope.Inputs;
		Scope.Declaration.Outputs = Scope.Outputs;
		NestedDeclarations.Add(Scope.Declaration);
	}

	// Declare this expression as a subgraph with the layer and blend scopes nested in it. It has no inputs, as the layer
	// scopes read the Input and ReadOnly pins themselves, and its single output is the first output of the terminal scope.
	FMaterialSubgraphDeclaration Declaration;
	Declaration.Outputs = MakeArrayView(&Scopes[TerminalScope].Outputs[0], 1);
	Declaration.OutputNestedScopes = MakeArrayView(&TerminalScope, 1);
	Declaration.NestedScopes = NestedDeclarations;
	Em.Subgraph(Declaration);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionLayerStack
///////////////////////////////////////////////////////////////////////////////
FMaterialLayerInput::FMaterialLayerInput()
	: InputType(FunctionInput_MAX)
{
}

FString FMaterialLayerInput::GetInputName() const
{
	if (InputType == FunctionInput_StaticBool || InputType == FunctionInput_MAX)
	{
		return FString();
	}

	const FString TypeString = UMaterialExpressionFunctionInput::GetInputTypeDisplayName(InputType);
	if (TypeString.IsEmpty())
	{
		return FString();
	}
	return FString::Printf(TEXT("%s (%s)"), *InputName.ToString(), *TypeString);
}

int32 UMaterialExpressionLayerStack::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return UE::Materials::GetMaterialBuildHost().MaterialCompiler_Error(*Compiler, RemovedError);
}

void UMaterialExpressionLayerStack::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Error(RemovedError));
}

void UMaterialExpressionLayerStack::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Layer Stack (Removed)"));
}

void UMaterialExpressionLayerStack::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(RemovedError, 40, OutToolTip);
}

FName UMaterialExpressionLayerStack::GetInputName(int32 InputIndex) const
{
	return LayerInputs.IsValidIndex(InputIndex) ? FName(LayerInputs[InputIndex].GetInputName()) : NAME_None;
}

FExpressionInput* UMaterialExpressionLayerStack::GetInput(int32 InputIndex)
{
	return LayerInputs.IsValidIndex(InputIndex) ? &LayerInputs[InputIndex] : nullptr;
}

TArrayView<FExpressionInput*> UMaterialExpressionLayerStack::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Reserve(LayerInputs.Num());
	for (FMaterialLayerInput& LayerInput : LayerInputs)
	{
		CachedInputs.Push(&LayerInput);
	}
	return CachedInputs;
}

EMaterialValueType UMaterialExpressionLayerStack::GetInputValueType(int32 InputIndex)
{
	return LayerInputs.IsValidIndex(InputIndex) ? UMaterialExpressionFunctionInput::GetMaterialTypeFromInputType(LayerInputs[InputIndex].InputType) : MCT_Unknown;
}

#endif // WITH_EDITOR
