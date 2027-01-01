// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialLayerSignature.h"

#if WITH_EDITOR

#include "Internationalization/Internationalization.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "MaterialLayerSignature"

namespace UE::MaterialLayers
{
	namespace Private
	{
		static bool IsReadOnlyInput(FFunctionExpressionInput const& InInput)
		{
			return InInput.ExpressionInput && InInput.ExpressionInput->BlendInputRelevance == EBlendInputRelevance::ReadOnly;
		}

		static FText GetAggregateDisplayName(UMaterialAggregate const* InAggregate)
		{
			if (!InAggregate)
			{
				return LOCTEXT("NoAggregate", "no aggregate");
			}
			if (InAggregate == MaterialAttributesAggregate::Get())
			{
				return LOCTEXT("MaterialAttributes", "MaterialAttributes");
			}
			return FText::FromString(InAggregate->GetName());
		}

		/** Checks the read-only input of a function against the read-only data the node passes. */
		static bool MatchesReadOnly(TConstArrayView<FFunctionExpressionInput> InFunctionInputs, FLayerSignature const& InSignature, FFormatNamedArguments& InOutArguments, FText& OutError)
		{
			FFunctionExpressionInput const* ReadOnlyInput = nullptr;
			for (FFunctionExpressionInput const& Input : InFunctionInputs)
			{
				if (!IsReadOnlyInput(Input))
				{
					continue;
				}
				if (ReadOnlyInput)
				{
					InOutArguments.Add(TEXT("First"), FText::FromName(ReadOnlyInput->ExpressionInput->InputName));
					InOutArguments.Add(TEXT("Second"), FText::FromName(Input.ExpressionInput->InputName));
					OutError = FText::Format(LOCTEXT("SeveralReadOnlyInputs", "The {Kind} {Function} has more than one read-only input ({First} and {Second})."), InOutArguments);
					return false;
				}
				ReadOnlyInput = &Input;
			}

			if (!ReadOnlyInput)
			{
				return true;
			}

			UMaterialExpressionFunctionInput const* Expression = ReadOnlyInput->ExpressionInput;
			InOutArguments.Add(TEXT("Input"), FText::FromName(Expression->InputName));
			if (Expression->InputType != FunctionInput_Aggregate)
			{
				OutError = FText::Format(LOCTEXT("ReadOnlyNotAggregate", "The read-only input {Input} of the {Kind} {Function} must be of type Aggregate."), InOutArguments);
				return false;
			}
			if (!InSignature.ReadOnly)
			{
				OutError = FText::Format(LOCTEXT("ReadOnlyWithoutNodeData", "The {Kind} {Function} has the read-only input {Input}, but the layers node passes no read-only data."), InOutArguments);
				return false;
			}

			UMaterialAggregate const* Aggregate = Expression->GetInputAggregate();
			if (Aggregate != InSignature.ReadOnly)
			{
				InOutArguments.Add(TEXT("Actual"), GetAggregateDisplayName(Aggregate));
				InOutArguments.Add(TEXT("Expected"), GetAggregateDisplayName(InSignature.ReadOnly));
				OutError = FText::Format(LOCTEXT("ReadOnlyWrongAggregate", "The read-only input {Input} of the {Kind} {Function} is of {Actual}, the layers node passes {Expected}."), InOutArguments);
				return false;
			}
			return true;
		}

		/** True when a payload pin declaring InAggregate, or none when bInIsAggregateTyped is false, fits the node's payload. */
		static bool MatchesPayloadPin(bool bInIsAggregateTyped, UMaterialAggregate const* InAggregate, FLayerSignature const& InSignature)
		{
			if (InSignature.Payload)
			{
				return bInIsAggregateTyped && InAggregate == InSignature.Payload;
			}
			return !bInIsAggregateTyped || InAggregate == MaterialAttributesAggregate::Get();
		}
	}

	FFunctionExpressionInput* FindReadOnlyInput(TArrayView<FFunctionExpressionInput> InOutFunctionInputs)
	{
		for (FFunctionExpressionInput& Input : InOutFunctionInputs)
		{
			if (Private::IsReadOnlyInput(Input))
			{
				return &Input;
			}
		}
		return nullptr;
	}

	FFunctionExpressionInput* FindLayerPayloadInput(TArrayView<FFunctionExpressionInput> InOutFunctionInputs)
	{
		for (FFunctionExpressionInput& Input : InOutFunctionInputs)
		{
			if (!Private::IsReadOnlyInput(Input))
			{
				return &Input;
			}
		}
		return nullptr;
	}

	FBlendPayloadInputs ResolveBlendPayloadInputs(TArrayView<FFunctionExpressionInput> InOutFunctionInputs)
	{
		FBlendPayloadInputs Result;

		// Bottom and Top carry the payload, MaterialAttributes or an aggregate. The read-only input is never one of them.
		auto IsPayloadInput = [](FFunctionExpressionInput const& InInput)
		{
			UMaterialExpressionFunctionInput const* Expression = InInput.ExpressionInput;
			if (!Expression || Expression->BlendInputRelevance == EBlendInputRelevance::ReadOnly)
			{
				return false;
			}
			return Expression->InputType == FunctionInput_MaterialAttributes || Expression->InputType == FunctionInput_Aggregate;
		};

		// Pass 1: explicit BlendInputRelevance tags.
		for (FFunctionExpressionInput& Input : InOutFunctionInputs)
		{
			if (!IsPayloadInput(Input))
			{
				continue;
			}
			EBlendInputRelevance const Rel = Input.ExpressionInput->BlendInputRelevance;
			if (!Result.Bottom && Rel == EBlendInputRelevance::Bottom)
			{
				Result.Bottom = &Input;
			}
			else if (!Result.Top && Rel == EBlendInputRelevance::Top)
			{
				Result.Top = &Input;
			}
		}

		if (Result.Bottom && Result.Top)
		{
			return Result;
		}

		// Pass 2: positional fallback over payload inputs with General relevance.
		for (FFunctionExpressionInput& Input : InOutFunctionInputs)
		{
			if (!IsPayloadInput(Input))
			{
				continue;
			}
			EBlendInputRelevance const Rel = Input.ExpressionInput->BlendInputRelevance;
			if (Rel == EBlendInputRelevance::Bottom || Rel == EBlendInputRelevance::Top)
			{
				continue;
			}
			if (!Result.Bottom)
			{
				Result.Bottom = &Input;
			}
			else if (!Result.Top)
			{
				Result.Top = &Input;
				return Result;
			}
		}

		return Result;
	}

	bool MatchesSignature(UMaterialFunctionInterface* InFunction, FLayerSignature const& InSignature, bool bInIsBlend, FText& OutError)
	{
		OutError = FText::GetEmpty();
		if (!InFunction)
		{
			return true;
		}

		TArray<FFunctionExpressionInput> Inputs;
		TArray<FFunctionExpressionOutput> Outputs;
		InFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(Inputs, Outputs);

		FFormatNamedArguments Arguments;
		Arguments.Add(TEXT("Kind"), bInIsBlend ? LOCTEXT("Blend", "blend") : LOCTEXT("Layer", "layer"));
		Arguments.Add(TEXT("Function"), FText::FromString(InFunction->GetName()));
		Arguments.Add(TEXT("Expected"), Private::GetAggregateDisplayName(InSignature.Payload ? InSignature.Payload.Get() : MaterialAttributesAggregate::Get()));

		if (!Private::MatchesReadOnly(Inputs, InSignature, Arguments, OutError))
		{
			return false;
		}

		// The node's Input is wired into a layer's first input that is not read-only whatever its type, so under a user aggregate that input must carry it
		if (!bInIsBlend && InSignature.Payload)
		{
			for (FFunctionExpressionInput const& Input : Inputs)
			{
				if (Private::IsReadOnlyInput(Input))
				{
					continue;
				}
				UMaterialExpressionFunctionInput const* Expression = Input.ExpressionInput;
				if (Expression && Expression->InputType != FunctionInput_Aggregate)
				{
					Arguments.Add(TEXT("Input"), FText::FromName(Expression->InputName));
					OutError = FText::Format(LOCTEXT("PayloadInputNotFirst", "The first input {Input} of the {Kind} {Function} receives the layer payload, it must be of {Expected}."), Arguments);
					return false;
				}
				break;
			}
		}

		for (FFunctionExpressionInput const& Input : Inputs)
		{
			UMaterialExpressionFunctionInput const* Expression = Input.ExpressionInput;
			if (!Expression || Private::IsReadOnlyInput(Input))
			{
				continue;
			}
			const bool bIsAggregateTyped = Expression->InputType == FunctionInput_Aggregate;
			if (!bIsAggregateTyped && Expression->InputType != FunctionInput_MaterialAttributes)
			{
				continue;
			}
			UMaterialAggregate const* Aggregate = Expression->GetInputAggregate();
			if (!Private::MatchesPayloadPin(bIsAggregateTyped, Aggregate, InSignature))
			{
				Arguments.Add(TEXT("Input"), FText::FromName(Expression->InputName));
				Arguments.Add(TEXT("Actual"), bIsAggregateTyped ? Private::GetAggregateDisplayName(Aggregate) : LOCTEXT("MaterialAttributes", "MaterialAttributes"));
				OutError = FText::Format(LOCTEXT("PayloadInputMismatch", "The input {Input} of the {Kind} {Function} is of {Actual}, the layers node carries {Expected}."), Arguments);
				return false;
			}
		}

		for (FFunctionExpressionOutput const& Output : Outputs)
		{
			UMaterialExpressionFunctionOutput const* Expression = Output.ExpressionOutput;
			if (!Expression)
			{
				continue;
			}
			UMaterialAggregate const* Aggregate = Expression->OutputAggregate;
			if (!Private::MatchesPayloadPin(Aggregate != nullptr, Aggregate, InSignature))
			{
				Arguments.Add(TEXT("Output"), FText::FromName(Expression->OutputName));
				Arguments.Add(TEXT("Actual"), Aggregate ? Private::GetAggregateDisplayName(Aggregate) : LOCTEXT("UndeclaredAggregate", "no declared aggregate"));
				OutError = FText::Format(LOCTEXT("PayloadOutputMismatch", "The output {Output} of the {Kind} {Function} is of {Actual}, the layers node carries {Expected}."), Arguments);
				return false;
			}
		}
		return true;
	}

	bool CanPackageMatchSignature(TConstArrayView<FName> InRootFunctionDependencies, FLayerSignature const& InSignature)
	{
		if (!InSignature.Payload)
		{
			return true;
		}
		UPackage const* Package = InSignature.Payload->GetPackage();
		return Package && InRootFunctionDependencies.Contains(Package->GetFName());
	}
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
