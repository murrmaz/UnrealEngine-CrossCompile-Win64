// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The convert and operator expression classes. The legacy translation of convert is in Engine, in an override of
// FMaterialExpressionTranslation. Operator has none.

#if WITH_EDITOR

#include "Algo/Find.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/MaterialExpressionConvert.h"
#include "Materials/MaterialExpressionOperator.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIREmitter.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

using MIR::FValueRef;

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionConvert
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionConvert::UMaterialExpressionConvert(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bHidePreviewWindow = true;
	MenuCategories.Add(LOCTEXT("Convert", "Convert"));
#endif
}

void UMaterialExpressionConvert::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const bool bNeedsNodeUpdate =
			PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, ConvertInputs)
		|| 	PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, ConvertMappings)
		|| 	PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, ConvertOutputs)
		||	PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, NodeName);

	if (bNeedsNodeUpdate)
	{
		RecreateOutputs();
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionConvert::PostEditChangeChainProperty(struct FPropertyChangedChainEvent& PropertyChangedEvent)
{
	static FProperty* ConvertInputsProperty = UMaterialExpressionConvert::StaticClass()->FindPropertyByName(
		GET_MEMBER_NAME_CHECKED(ThisClass, ConvertInputs)
	);

	static FProperty* ConvertOutputsProperty = UMaterialExpressionConvert::StaticClass()->FindPropertyByName(
		GET_MEMBER_NAME_CHECKED(ThisClass, ConvertOutputs)
	);

	const bool bNeedsNodeUpdate =
			PropertyChangedEvent.PropertyChain.Contains(ConvertInputsProperty)
		||	PropertyChangedEvent.PropertyChain.Contains(ConvertOutputsProperty);

	if (bNeedsNodeUpdate)
	{
		RecreateOutputs();
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeChainProperty(PropertyChangedEvent);
}

void UMaterialExpressionConvert::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(NodeName);
}

void UMaterialExpressionConvert::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (ConvertInputs.IsValidIndex(InputIndex))
	{
		OutToolTip.Add(MaterialExpressionConvertType::ToText(ConvertInputs[InputIndex].Type).ToString());
	}
	else if (ConvertOutputs.IsValidIndex(OutputIndex))
	{
		OutToolTip.Add(MaterialExpressionConvertType::ToText(ConvertOutputs[OutputIndex].Type).ToString());
	}
}

int32 UMaterialExpressionConvert::CountInputs() const
{
	return ConvertInputs.Num();
}

EMaterialValueType UMaterialExpressionConvert::GetInputValueType(int32 InputIndex)
{
	if (ConvertInputs.IsValidIndex(InputIndex))
	{
		return MaterialExpressionConvertType::ToMaterialValueType(ConvertInputs[InputIndex].Type);
	}

	checkNoEntry();
	return MCT_Float;
}

FExpressionInput* UMaterialExpressionConvert::GetInput(int32 InputIndex)
{
	if (ConvertInputs.IsValidIndex(InputIndex))
	{
		return &ConvertInputs[InputIndex].ExpressionInput;
	}

	return nullptr;
}

EMaterialValueType UMaterialExpressionConvert::GetOutputValueType(int32 OutputIndex)
{
	if (ConvertOutputs.IsValidIndex(OutputIndex))
	{
		return MaterialExpressionConvertType::ToMaterialValueType(ConvertOutputs[OutputIndex].Type);
	}

	checkNoEntry();
	return MCT_Float;
}

TArray<FExpressionOutput>& UMaterialExpressionConvert::GetOutputs()
{
	RecreateOutputs();
	return Outputs;
}

bool UMaterialExpressionConvert::CanDeletePin(bool bInputPin, int32 PinIndex) const
{
	return true;
}

void UMaterialExpressionConvert::DeletePin(bool bInputPin, int32 PinIndex)
{
	if (bInputPin)
	{
		if (ConvertInputs.IsValidIndex(PinIndex))
		{
			ConvertInputs.RemoveAt(PinIndex);
		}
	}
	else if (ConvertOutputs.IsValidIndex(PinIndex))
	{
		ConvertOutputs.RemoveAt(PinIndex);
		RecreateOutputs();
	}

	// Clean up any stale ConvertMappings
	for (auto ConvertMappingIter = ConvertMappings.CreateIterator(); ConvertMappingIter; ++ConvertMappingIter)
	{
		if (!ConvertInputs.IsValidIndex(ConvertMappingIter->InputIndex) ||
			!ConvertOutputs.IsValidIndex(ConvertMappingIter->OutputIndex))
		{
			ConvertMappingIter.RemoveCurrent();
			continue;
		}
	}

	UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
}

void UMaterialExpressionConvert::RecreateOutputs()
{
	TArray<FExpressionOutput, TInlineAllocator<8>> NewOutputs;
	NewOutputs.AddDefaulted(ConvertOutputs.Num());
	UE::Materials::SetExpressionOutputs(Outputs, NewOutputs);
}

void UMaterialExpressionConvert::Build(FMaterialEmitter& Em)
{
	TArray<FValueRef, TInlineAllocator<8>> InputValues;
	InputValues.Init(nullptr, ConvertInputs.Num());

	for (int32 OutputIndex = 0; OutputIndex < ConvertOutputs.Num(); ++OutputIndex)
	{
		const FMaterialExpressionConvertOutput& ConvertOutput = ConvertOutputs[OutputIndex];
		FValueRef OutComponents[4] = { nullptr, nullptr, nullptr, nullptr };

		for (const FMaterialExpressionConvertMapping& Mapping : ConvertMappings)
		{
			// We only care about mappings relevant to this output
			if (Mapping.OutputIndex != OutputIndex)
			{
				continue;
			}

			const int32 OutputComponentIndex = Mapping.OutputComponentIndex;
			if (!MaterialExpressionConvertType::IsValidComponentIndex(OutputComponentIndex, ConvertOutput.Type))
			{
				UE_MIR_ERROR(Em, TEXT("Convert mapping's output component `%d` is invalid."), OutputComponentIndex);
			}

			const int32 InputIndex = Mapping.InputIndex;
			if (!ConvertInputs.IsValidIndex(InputIndex))
			{
				UE_MIR_ERROR(Em, TEXT("Convert mapping's input `%d` is invalid."), InputIndex);
			}

			FMaterialExpressionConvertInput& ConvertInput = ConvertInputs[InputIndex];
			const int32 InputComponentIndex = Mapping.InputComponentIndex;
			if (!MaterialExpressionConvertType::IsValidComponentIndex(InputComponentIndex, ConvertInput.Type))
			{
				UE_MIR_ERROR(Em, TEXT("Convert mapping's input component `%d` is invalid."), InputComponentIndex);
			}

			// If not already emitted, read the input value, cast it to the specified input
			// type and cache it into an array, as each input could be used multiple times
			// by output values.
			if (!InputValues[InputIndex])
			{
				// Read the input's value (or read float zero if disconnected).
				InputValues[InputIndex] = Em.InputDefaultFloat4(&ConvertInput.ExpressionInput, ConvertInput.DefaultValue);

				// Compatibility mode: like legacy, a connected input with no value leaves the component at its output default.
				if (!InputValues[InputIndex])
				{
					continue;
				}

				// Forward upstream poison so its error is reported, instead of masking it below.
				UE_MIR_CHECK(Em, InputValues[InputIndex]);

				// Expect type to be primitive.
				TOptional<MIR::FPrimitive> InputPrimitiveType = InputValues[InputIndex]->Type.AsPrimitive();
				if (!InputPrimitiveType)
				{
					UE_MIR_ERROR(Em, TEXT("Input `%d` of type `%s` is not primitive."), InputComponentIndex, *InputValues[InputIndex]->Type.GetSpelling());
				}

				// Determine the target type.
				MIR::FType InputType = MIR::FType::MakeVector(InputPrimitiveType->ScalarKind, MaterialExpressionConvertType::GetComponentCount(ConvertInput.Type));

				// Cast the input value to the target type.
				InputValues[InputIndex] = Em.Cast(InputValues[InputIndex], InputType);
			}

			// Subscript the input value to the specified component index.
			OutComponents[OutputComponentIndex] = Em.Subscript(InputValues[InputIndex], InputComponentIndex);
		}

		const int32 OutputNumComponents = MaterialExpressionConvertType::GetComponentCount(ConvertOutput.Type);

		// For any component still unset, give assign it to the default value.
		for (int32 OutputComponentIndex = 0; OutputComponentIndex < OutputNumComponents; ++OutputComponentIndex)
		{
			// If we don't have a compile result here, default it to a that component's default value
			if (!OutComponents[OutputComponentIndex])
			{
				OutComponents[OutputComponentIndex] = Em.ConstantFloat(ConvertOutput.DefaultValue.Component(OutputComponentIndex));
			}
		}

		// Finally create the output dimensional value by combining the output components.
		FValueRef OutValue;
		switch (OutputNumComponents)
		{
			case 1: OutValue = OutComponents[0]; break;
			case 2: OutValue = Em.Vector2(OutComponents[0], OutComponents[1]); break;
			case 3: OutValue = Em.Vector3(OutComponents[0], OutComponents[1], OutComponents[2]); break;
			case 4: OutValue = Em.Vector4(OutComponents[0], OutComponents[1], OutComponents[2], OutComponents[3]); break;

			default:
				OutValue = Em.Errorf(TEXT("Convert node has an invalid component count of %d"), OutputNumComponents);
				break;
		}

		Em.Output(OutputIndex, OutValue);
	}
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionOperator
///////////////////////////////////////////////////////////////////////////////

/** Array of Operators that allow adding inputs */
static const EMaterialExpressionOperatorKind VariableInputsExpressionOperators[] = {
	EMaterialExpressionOperatorKind::Add,
	EMaterialExpressionOperatorKind::Multiply
};

static constexpr MIR::EOperator MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind Operator)
{
	return static_cast<MIR::EOperator>(static_cast<uint32>(Operator) + 1);
}

// Checks to make sure the two enums are aligned.
static_assert(MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind::BitwiseNot) == MIR::UO_BitwiseNot);
static_assert(MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind::Sign) == MIR::UO_Sign);
static_assert(MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind::BitwiseAnd) == MIR::BO_BitwiseAnd);
static_assert(MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind::Smoothstep) == MIR::TO_Smoothstep);

static uint32 GetMaterialExpressionOperatorArity(EMaterialExpressionOperatorKind Operator)
{
	return MIR::GetOperatorArity(MaterialExpressionOperatorToMIR(Operator));
}

static bool OperatorSupportsVariablePinCount(EMaterialExpressionOperatorKind InOperator)
{
	return Algo::Find(VariableInputsExpressionOperators, InOperator) != nullptr;
}

UMaterialExpressionOperator::UMaterialExpressionOperator(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// Initialize default inputs
	for (uint32 i = 0; i < Arity; i++)
	{
		DynamicInputs.Add(FMaterialExpressionOperatorInput());
	}
}

void UMaterialExpressionOperator::AddInputPin()
{
	DynamicInputs.Add(FMaterialExpressionOperatorInput());
	PreEditChange(nullptr);
	PostEditChange();
}

bool UMaterialExpressionOperator::CanDeletePin(bool bInputPin, int32 PinIndex) const
{
	return (uint32(DynamicInputs.Num()) > Arity);
}

void UMaterialExpressionOperator::DeletePin(bool bInputPin, int32 PinIndex)
{
	if (DynamicInputs.IsValidIndex(PinIndex))
	{
		DynamicInputs.RemoveAt(PinIndex);
	}
	UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	UE::MaterialBuild::GetEngineHost().RefreshExpressionGraphNode(*this);
}

int32 UMaterialExpressionOperator::CountInputs() const
{
	return DynamicInputs.Num();
}

FExpressionInput* UMaterialExpressionOperator::GetInput(int32 InputIndex)
{
	return (DynamicInputs.IsValidIndex(InputIndex)) ? &DynamicInputs[InputIndex].ExpressionInput : nullptr;
}

FName UMaterialExpressionOperator::GetInputName(int32 InputIndex) const
{
	// if InputIndex is 0-25, return name: A-Z
	if (InputIndex < 26)
	{
		TCHAR Letter = TCHAR('A' + InputIndex);
		return FName(*FString::Printf(TEXT("%c"), Letter));
	}
	// return name: Input N
	return FName(*FString::Printf(TEXT("Input %d"), InputIndex + 1));
}

void UMaterialExpressionOperator::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(UEnum::GetDisplayValueAsText(Operator).ToString());
}

FText UMaterialExpressionOperator::GetKeywords() const
{
	return FText::FromString(TEXT("operator"));
}

FText UMaterialExpressionOperator::GetCreationName() const
{
	return FText::FromString(TEXT("Operator"));
}

void UMaterialExpressionOperator::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	UMaterialExpression::PostEditChangeProperty(PropertyChangedEvent);

	bool bNeedsUpdate = false;

	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, DynamicInputs))
	{
		bNeedsUpdate = true;
	}

	if (PropertyChangedEvent.GetPropertyName() == TEXT("Operator"))
	{
		const uint32 ArityNew = GetMaterialExpressionOperatorArity(Operator);
		const bool bAllowAddPinNew = OperatorSupportsVariablePinCount(Operator);

		// Resize if switching between fixed and flexible operators, OR if the arity change
		if (Arity != ArityNew || bAllowAddPin != bAllowAddPinNew)
		{
			// If the operator remains flexible before and after, and DynamicInputs don't need to be updated according to Arity
			// Otherwise, resize
			if (!bAllowAddPinNew || !bAllowAddPin)
			{
				DynamicInputs.SetNum(ArityNew, EAllowShrinking::Yes);
			}
			Arity = ArityNew;
			bAllowAddPin = bAllowAddPinNew;
			bNeedsUpdate = true;
		}
	}

	if (bNeedsUpdate)
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}
}

void UMaterialExpressionOperator::PostLoad()
{
	Arity = GetMaterialExpressionOperatorArity(Operator);
	UMaterialExpression::PostLoad();
}

void UMaterialExpressionOperator::Build(FMaterialEmitter& Em)
{
	FValueRef AValue = Em.CompileWithDefaultFloat(&DynamicInputs[0].ExpressionInput, DynamicInputs[0].ConstValue);
	if (bAllowAddPin)
	{
		MIR::EOperator OpMIR = MaterialExpressionOperatorToMIR(Operator);

		// Apply operation to iteratively to all input values
		FValueRef Value = AValue;
		for (int32 i = 1; i < DynamicInputs.Num(); i++)
		{
			FValueRef CurValue = Em.CompileWithDefaultFloat(&DynamicInputs[i].ExpressionInput, DynamicInputs[i].ConstValue);
			Value = Em.Operator(OpMIR, Value, CurValue);
		}

		Em.Output(0, Value);
	}
	else
	{
		MIR::EOperator OpMIR = MaterialExpressionOperatorToMIR(Operator);
		int32 OperatorArity = MIR::GetOperatorArity(OpMIR);

		FValueRef BValue = OperatorArity >= 2 ? Em.CompileWithDefaultFloat(&DynamicInputs[1].ExpressionInput, DynamicInputs[1].ConstValue) : FValueRef{};
		FValueRef CValue = OperatorArity >= 3 ? Em.CompileWithDefaultFloat(&DynamicInputs[2].ExpressionInput, DynamicInputs[2].ConstValue) : FValueRef{};

		Em.Output(0, Em.Operator(OpMIR, AValue, BValue, CValue));
	}
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
