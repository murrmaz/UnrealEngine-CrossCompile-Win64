// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The material function call, input and output expression classes. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"

#if WITH_EDITOR
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialCookDeterminism.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialProperty.h"
#include "Materials/SubstrateTranslatorDataInterface.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "MIR/MIRUtils.h"
#include "Misc/MessageDialog.h"
#include "UObject/UnrealType.h"

/** Finds an input in the passed in array with a matching Id. */
static const FFunctionExpressionInput* FindInputById(const FGuid& Id, const TArray<FFunctionExpressionInput>& Inputs)
{
	for (int32 InputIndex = 0; InputIndex < Inputs.Num(); InputIndex++)
	{
		const FFunctionExpressionInput& CurrentInput = Inputs[InputIndex];
		if (CurrentInput.ExpressionInputId == Id)
		{
			return &CurrentInput;
		}
	}
	return nullptr;
}

/** Finds an input in the passed in array with a matching name. */
static const FFunctionExpressionInput* FindInputByName(const FName& Name, const TArray<FFunctionExpressionInput>& Inputs)
{
	for (int32 InputIndex = 0; InputIndex < Inputs.Num(); InputIndex++)
	{
		const FFunctionExpressionInput& CurrentInput = Inputs[InputIndex];
		if (CurrentInput.ExpressionInput && CurrentInput.ExpressionInput->InputName == Name)
		{
			return &CurrentInput;
		}
	}
	return nullptr;
}

/** Finds an output in the passed in array with a matching Id. */
static int32 FindOutputIndexById(const FGuid& Id, const TArray<FFunctionExpressionOutput>& Outputs)
{
	for (int32 OutputIndex = 0; OutputIndex < Outputs.Num(); OutputIndex++)
	{
		const FFunctionExpressionOutput& CurrentOutput = Outputs[OutputIndex];
		if (CurrentOutput.ExpressionOutputId == Id)
		{
			return OutputIndex;
		}
	}
	return INDEX_NONE;
}

/** Finds an output in the passed in array with a matching name. */
static int32 FindOutputIndexByName(const FName& Name, const TArray<FFunctionExpressionOutput>& Outputs)
{
	for (int32 OutputIndex = 0; OutputIndex < Outputs.Num(); OutputIndex++)
	{
		const FFunctionExpressionOutput& CurrentOutput = Outputs[OutputIndex];
		if (CurrentOutput.ExpressionOutput && CurrentOutput.ExpressionOutput->OutputName == Name)
		{
			return OutputIndex;
		}
	}
	return INDEX_NONE;
}

/** Whether UpdateFromFunctionResource(false, false) would leave FunctionCall and the inputs connected to its outputs unchanged. */
static bool IsFunctionCallUpToDate(UMaterialExpressionMaterialFunctionCall& FunctionCall)
{
	TArray<FFunctionExpressionInput> Inputs;
	TArray<FFunctionExpressionOutput> Outputs;
	if (FunctionCall.MaterialFunction)
	{
		FunctionCall.MaterialFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(Inputs, Outputs);
	}

	if (Inputs.Num() != FunctionCall.FunctionInputs.Num()
		|| Outputs.Num() != FunctionCall.FunctionOutputs.Num()
		|| Outputs.Num() != FunctionCall.Outputs.Num())
	{
		return false;
	}

	for (int32 InputIndex = 0; InputIndex < Inputs.Num(); ++InputIndex)
	{
		// The update keeps the connection of the first input with the same id and takes the name from the function.
		const FFunctionExpressionInput& CurrentInput = FunctionCall.FunctionInputs[InputIndex];
		if (CurrentInput.ExpressionInput != Inputs[InputIndex].ExpressionInput
			|| CurrentInput.ExpressionInputId != Inputs[InputIndex].ExpressionInputId
			|| !CurrentInput.Input.InputName.IsEqual(Inputs[InputIndex].Input.InputName, ENameCase::CaseSensitive)
			|| FindInputById(CurrentInput.ExpressionInputId, FunctionCall.FunctionInputs) != &CurrentInput)
		{
			return false;
		}
	}

	for (int32 OutputIndex = 0; OutputIndex < Outputs.Num(); ++OutputIndex)
	{
		const FFunctionExpressionOutput& CurrentOutput = FunctionCall.FunctionOutputs[OutputIndex];
		if (CurrentOutput.ExpressionOutput != Outputs[OutputIndex].ExpressionOutput
			|| CurrentOutput.ExpressionOutputId != Outputs[OutputIndex].ExpressionOutputId
			|| !UE::Materials::IsSameExpressionOutput(CurrentOutput.Output, Outputs[OutputIndex].Output)
			|| !UE::Materials::IsSameExpressionOutput(FunctionCall.Outputs[OutputIndex], Outputs[OutputIndex].Output))
		{
			return false;
		}
	}

	if (FunctionCall.MaterialFunction)
	{
		// With unchanged outputs, the update still breaks references to an invalid output index and remaps duplicate output ids.
		const auto IsReferenceUpToDate = [&FunctionCall](const FExpressionInput& Input)
		{
			return Input.Expression != &FunctionCall
				|| (FunctionCall.FunctionOutputs.IsValidIndex(Input.OutputIndex)
					&& FindOutputIndexById(FunctionCall.FunctionOutputs[Input.OutputIndex].ExpressionOutputId, FunctionCall.FunctionOutputs) == Input.OutputIndex);
		};

		TConstArrayView<TObjectPtr<UMaterialExpression>> ReferencingExpressions;
		if (FunctionCall.Material)
		{
			for (int32 PropertyIndex = 0; PropertyIndex < MP_MAX; ++PropertyIndex)
			{
				const FExpressionInput* MaterialInput = FunctionCall.Material->GetEditorOnlyData()->GetExpressionInputForProperty((EMaterialProperty)PropertyIndex);
				if (MaterialInput && !IsReferenceUpToDate(*MaterialInput))
				{
					return false;
				}
			}
			ReferencingExpressions = FunctionCall.Material->GetEditorOnlyData()->ExpressionCollection.Expressions;
		}
		else if (FunctionCall.Function)
		{
			ReferencingExpressions = FunctionCall.Function->GetExpressions();
		}

		for (UMaterialExpression* Expression : ReferencingExpressions)
		{
			if (!Expression)
			{
				continue;
			}
			for (FExpressionInputIterator It{ Expression }; It; ++It)
			{
				if (!IsReferenceUpToDate(*It.Input))
				{
					return false;
				}
			}
		}
	}
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionMaterialFunctionCall
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionMaterialFunctionCall::UMaterialExpressionMaterialFunctionCall(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, bShowUnusedPins(true)
{
	bShowOutputNameOnPin = true;
	bHidePreviewWindow = true;

	// Function calls created without a function should be pinless by default
	FunctionInputs.Empty();
	FunctionOutputs.Empty();
	Outputs.Empty();
}

void UMaterialExpressionMaterialFunctionCall::PostLoad()
{
	if (MaterialFunction)
	{
		MaterialFunction->ConditionalPreload();
		MaterialFunction->ConditionalPostLoad();
	}

	Super::PostLoad();
}

bool UMaterialExpressionMaterialFunctionCall::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
	if (UMaterialFunctionInterface* MaterialFunctionInterface = MaterialFunction)
	{
		if (!MaterialFunctionInterface->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(Predicate))
		{
			return false;
		}
		if (!Predicate(MaterialFunctionInterface))
		{
			return false;
		}
	}
	return true;
}

void UMaterialExpressionMaterialFunctionCall::GetDependentFunctions(TArray<UMaterialFunctionInterface*>& DependentFunctions) const
{
	IterateDependentFunctions([&DependentFunctions](UMaterialFunctionInterface* InMaterialFunction) -> bool
	{
		DependentFunctions.AddUnique(InMaterialFunction);
		return true;
	});
}

void UMaterialExpressionMaterialFunctionCall::PreEditChange(FProperty* PropertyAboutToChange)
{
	if (PropertyAboutToChange && PropertyAboutToChange->GetFName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MaterialFunction))
	{
		// Save off the previous MaterialFunction value
		SavedMaterialFunction = MaterialFunction;
	}
	Super::PreEditChange(PropertyAboutToChange);
}

void UMaterialExpressionMaterialFunctionCall::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MaterialFunction))
	{
		// Set the new material function
		SetMaterialFunctionEx(SavedMaterialFunction, MaterialFunction);
		SavedMaterialFunction = nullptr;
	}
	else if (PropertyChangedEvent.ChangeType == EPropertyChangeType::Redirected)
	{
		// Refresh from the current material function as it may have been redirected to a different value
		UpdateFromFunctionResource();
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionMaterialFunctionCall::Build(FMaterialEmitter& Em)
{
	if (!MaterialFunction)
	{
		FString Message = TEXT("Missing Material Function");
		MaterialTranslation::AppendMissingPackageDependencies(this, Message);
		MIR::FValueRef MissingFunctionError = Em.Error(Message);
		for (int32 OutputIndex = 0; OutputIndex < GetOutputs().Num(); ++OutputIndex)
		{
			Em.Output(OutputIndex, MissingFunctionError);
		}
		return;
	}

	MIR::TTemporaryArray<FMaterialSubgraphOutputMapping> OutputMappings{ FunctionOutputs.Num() };
	for (int i = 0; i < FunctionOutputs.Num(); ++i)
	{
		OutputMappings[i].Expression  = FunctionOutputs[i].ExpressionOutput.Get();
		OutputMappings[i].OutputIndex = 0; // Note: UMaterialExpressionFunctionOutput have a single bypass expression output
	}
	// Pass FunctionParameterInfo so that material parameters inside layer/blend functions are scoped with
	// {Name, LayerParameter/BlendParameter, Index}.
	Em.Subgraph(MaterialFunction->GetFName(), FunctionInputs.Num(), OutputMappings, FunctionParameterInfo, MaterialFunction);
}

void UMaterialExpressionMaterialFunctionCall::GetCaption(TArray<FString>& OutCaptions) const
{
	if (MaterialFunction)
	{
		FString UserExposedCaption = MaterialFunction->GetUserExposedCaption();
		if (!UserExposedCaption.IsEmpty())
		{
			OutCaptions.Add(UserExposedCaption);
		}
		else
		{
			OutCaptions.Add(MaterialFunction->GetName());
		}
	}
	else
	{
		OutCaptions.Add(TEXT("Unspecified Function"));
	}
}

void UMaterialExpressionMaterialFunctionCall::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	if (Analysis.ShouldUpdateFunctionExpressions())
	{
		Analysis.AnalyzeFunction(MaterialFunction);

		// Update the function call node, so it can relink inputs and outputs as needed
		// Update even if MaterialFunctionNode->MaterialFunction is NULL, because we need to remove the invalid inputs in that case
		UpdateFromFunctionResource();
	}
}

TArrayView<FExpressionInput*> UMaterialExpressionMaterialFunctionCall::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Reserve(FunctionInputs.Num());
	for (int32 i = 0; i < FunctionInputs.Num(); i++)
	{
		CachedInputs.Add(&FunctionInputs[i].Input);
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionMaterialFunctionCall::GetInput(int32 InputIndex)
{
	return FunctionInputs.IsValidIndex(InputIndex) ? &FunctionInputs[InputIndex].Input : nullptr;
}

static const TCHAR* GetInputTypeName(uint8 InputType)
{
	const static TCHAR* TypeNames[FunctionInput_MAX] =
	{
		TEXT("S"),
		TEXT("V2"),
		TEXT("V3"),
		TEXT("V4"),
		TEXT("T2d"),
		TEXT("TCube"),
		TEXT("T2dArr"),
		TEXT("TVol"),
		TEXT("SB"),
		TEXT("MA"),
		TEXT("TExt"),
		TEXT("B"),
		TEXT("Stra"),
		TEXT("Agg")
	};

	check(InputType < FunctionInput_MAX);
	return TypeNames[InputType];
}

FName UMaterialExpressionMaterialFunctionCall::GetInputNameWithType(int32 InputIndex, bool bWithType) const
{
	if (InputIndex < FunctionInputs.Num())
	{
		if (FunctionInputs[InputIndex].ExpressionInput != nullptr && bWithType)
		{
			return *FString::Printf(TEXT("%s (%s)"), *FunctionInputs[InputIndex].Input.InputName.ToString(), GetInputTypeName(FunctionInputs[InputIndex].ExpressionInput->InputType));
		}
		else
		{
			return FunctionInputs[InputIndex].Input.InputName;
		}
	}
	return NAME_None;
}

FName UMaterialExpressionMaterialFunctionCall::GetInputName(int32 InputIndex) const
{
	return GetInputNameWithType(InputIndex, true);
}

bool UMaterialExpressionMaterialFunctionCall::IsInputConnectionRequired(int32 InputIndex) const
{
	if (InputIndex < FunctionInputs.Num() && FunctionInputs[InputIndex].ExpressionInput != nullptr)
	{
		return !FunctionInputs[InputIndex].ExpressionInput->bUsePreviewValueAsDefault;
	}
	return true;
}

static FString GetInputDefaultValueString(EFunctionInputType InputType, const FVector4f& PreviewValue)
{
	static_assert(FunctionInput_Scalar < FunctionInput_Vector4, "Enum values out of order.");
	check(InputType <= FunctionInput_Vector4);

	FString ValueString = FString::Printf(TEXT("DefaultValue = (%.2f"), PreviewValue.X);
	
	if (InputType >= FunctionInput_Vector2)
	{
		ValueString += FString::Printf(TEXT(", %.2f"), PreviewValue.Y);
	}

	if (InputType >= FunctionInput_Vector3)
	{
		ValueString += FString::Printf(TEXT(", %.2f"), PreviewValue.Z);
	}

	if (InputType >= FunctionInput_Vector4)
	{
		ValueString += FString::Printf(TEXT(", %.2f"), PreviewValue.W);
	}

	return ValueString + TEXT(")");
}

FString UMaterialExpressionMaterialFunctionCall::GetDescription() const
{
	FString Result = FString(*GetClass()->GetName()).Mid(FCString::Strlen(TEXT("MaterialExpression")));
	Result += TEXT(" (");
	Result += Super::GetDescription();
	Result += TEXT(")");
	return Result;
}

void UMaterialExpressionMaterialFunctionCall::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip) 
{
	if (MaterialFunction)
	{
		if (InputIndex != INDEX_NONE)
		{
			if (FunctionInputs.IsValidIndex(InputIndex))
			{
				UMaterialExpressionFunctionInput* InputExpression = FunctionInputs[InputIndex].ExpressionInput;
				if (InputExpression)
				{
					ConvertToMultilineToolTip(InputExpression->Description, 40, OutToolTip);
					if (InputExpression->bUsePreviewValueAsDefault)
					{
						// Can't build a tooltip of an arbitrary expression chain
						if (InputExpression->Preview.Expression)
						{
							OutToolTip.Insert(FString("DefaultValue = Custom expressions"), 0);

							// Add a line after the default value string
							OutToolTip.Insert(FString(), 1);
						}
						else if (InputExpression->InputType <= FunctionInput_Vector4)
						{
							// Add a string for the default value at the top
							OutToolTip.Insert(GetInputDefaultValueString((EFunctionInputType)InputExpression->InputType, InputExpression->PreviewValue), 0);

							// Add a line after the default value string
							OutToolTip.Insert(FString(), 1);
						}
					}
				}
			}
		}
		else if (OutputIndex != INDEX_NONE)
		{
			if (FunctionOutputs.IsValidIndex(OutputIndex))
			{
				UMaterialExpressionFunctionOutput* OutputExpression = FunctionOutputs[OutputIndex].ExpressionOutput;
				if (OutputExpression)
				{
					ConvertToMultilineToolTip(OutputExpression->Description, 40, OutToolTip);
				}
			}
		}
	}
}

void UMaterialExpressionMaterialFunctionCall::GetExpressionToolTip(TArray<FString>& OutToolTip) 
{
	if (MaterialFunction)
	{
		const FString& Description = MaterialFunction->GetDescriptionText().ToString();
		ConvertToMultilineToolTip(Description, 40, OutToolTip);
	}
}

bool UMaterialExpressionMaterialFunctionCall::SetMaterialFunction(UMaterialFunctionInterface* NewMaterialFunction)
{
	// Remember the current material function
	UMaterialFunctionInterface* OldFunction = MaterialFunction;

	return SetMaterialFunctionEx(OldFunction, NewMaterialFunction);
}

bool UMaterialExpressionMaterialFunctionCall::SetMaterialFunctionEx(
	UMaterialFunctionInterface* OldFunctionResource, 
	UMaterialFunctionInterface* NewFunctionResource)
{
	// See if Outer is another material function
	UMaterialFunctionInterface* ThisFunctionResource = Cast<UMaterialFunction>(GetOuter());

	if (NewFunctionResource 
		&& ThisFunctionResource
		&& NewFunctionResource->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IsDependent(ThisFunctionResource))
	{
		// Prevent recursive function call graphs
		FMessageDialog::Open( EAppMsgType::Ok, NSLOCTEXT("MaterialExpressions", "Error_CircularFunctionDependency", "Can't use that material function as it would cause a circular dependency.") );
		NewFunctionResource = nullptr;
	}

	MaterialFunction = NewFunctionResource;

	// Store the original inputs and outputs
	TArray<FFunctionExpressionInput> OriginalInputs = FunctionInputs;
	TArray<FFunctionExpressionOutput> OriginalOutputs = FunctionOutputs;

	FunctionInputs.Empty();
	FunctionOutputs.Empty();
	Outputs.Empty();

	if (NewFunctionResource)
	{
		// Get the current inputs and outputs
		NewFunctionResource->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(FunctionInputs, FunctionOutputs);

		for (int32 InputIndex = 0; InputIndex < FunctionInputs.Num(); InputIndex++)
		{
			FFunctionExpressionInput& CurrentInput = FunctionInputs[InputIndex];
			check(CurrentInput.ExpressionInput);
			const FFunctionExpressionInput* OriginalInput = FindInputByName(CurrentInput.ExpressionInput->InputName, OriginalInputs);

			if (OriginalInput)
			{
				// If there is an input whose name matches the original input, even if they are from different functions, maintain the connection
				CurrentInput.Input = OriginalInput->Input;
			}
		}

		for (int32 OutputIndex = 0; OutputIndex < FunctionOutputs.Num(); OutputIndex++)
		{
			Outputs.Add(FunctionOutputs[OutputIndex].Output);
		}
	}

	// Fixup even if NewFunctionResource is nullptr, because we have to clear old connections
	if (OldFunctionResource && OldFunctionResource != NewFunctionResource)
	{
		TArray<FExpressionInput*> MaterialInputs;
		if (Material)
		{
			MaterialInputs.Empty(MP_MAX);
			for (int32 InputIndex = 0; InputIndex < MP_MAX; InputIndex++)
			{
				auto Input = Material->GetEditorOnlyData()->GetExpressionInputForProperty((EMaterialProperty)InputIndex);

				if(Input)
				{
					MaterialInputs.Add(Input);
				}
			}

			// Fixup any references that the material or material inputs had to the function's outputs, maintaining links with the same output name
			FixupReferencingExpressions(FunctionOutputs, OriginalOutputs, Material->GetEditorOnlyData()->ExpressionCollection.Expressions, MaterialInputs, true);
		}
		else if (Function)
		{
			// Fixup any references that the material function had to the function's outputs, maintaining links with the same output name
			FixupReferencingExpressions(FunctionOutputs, OriginalOutputs, Function->GetExpressions(), MaterialInputs, true);
		}
	}

	// Recreate the pins of this node after material function set
	UE::MaterialBuild::GetEngineHost().RecreateExpressionGraphNode(*this);

	return NewFunctionResource != nullptr;
}

void UMaterialExpressionMaterialFunctionCall::UpdateFromFunctionResource(bool bRecreateAndLinkNode, bool bUpdateCalledFunction)
{
	if (MaterialFunction && bUpdateCalledFunction)
	{
		// Recursively update any function call nodes in the function
		MaterialFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().UpdateFromFunctionResource();
	}

	// Refreshes reach call nodes in objects that other threads may be reading or saving (called functions, a material
	// instance's base material), so a node that is already up to date is not rewritten.
	if (IsFunctionCallUpToDate(*this))
	{
		return;
	}

	TArray<FFunctionExpressionInput> OriginalInputs = MoveTemp(FunctionInputs);
	TArray<FFunctionExpressionOutput> OriginalOutputs = MoveTemp(FunctionOutputs);

	FunctionInputs.Reserve(OriginalInputs.Num());
	FunctionOutputs.Reserve(OriginalOutputs.Num());
	Outputs.Reset();

	if (MaterialFunction)
	{
		// Get the function's current inputs and outputs
		MaterialFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(FunctionInputs, FunctionOutputs);

		for (int32 InputIndex = 0; InputIndex < FunctionInputs.Num(); InputIndex++)
		{
			FFunctionExpressionInput& CurrentInput = FunctionInputs[InputIndex];
			check(CurrentInput.ExpressionInput);
			const FFunctionExpressionInput* OriginalInput = FindInputById(CurrentInput.ExpressionInputId, OriginalInputs);

			if (OriginalInput)
			{
				// Maintain the input connection if an input with matching Id is found, but propagate the new name
				// This way function inputs names can be changed without affecting material connections
				const FName TempInputName = CurrentInput.Input.InputName;
				CurrentInput.Input = OriginalInput->Input;
				CurrentInput.Input.InputName = TempInputName;
			}
		}

		for (int32 OutputIndex = 0; OutputIndex < FunctionOutputs.Num(); OutputIndex++)
		{
			Outputs.Add(FunctionOutputs[OutputIndex].Output);
		}

		TArray<FExpressionInput*> MaterialInputs;
		if (Material)
		{
			MaterialInputs.Empty(MP_MAX);
			for (int32 InputIndex = 0; InputIndex < MP_MAX; InputIndex++)
			{
				auto Input = Material->GetEditorOnlyData()->GetExpressionInputForProperty((EMaterialProperty)InputIndex);

				if(Input)
				{
					MaterialInputs.Add(Input);
				}
			}
			
			// Fixup any references that the material or material inputs had to the function's outputs
			FixupReferencingExpressions(FunctionOutputs, OriginalOutputs, Material->GetEditorOnlyData()->ExpressionCollection.Expressions, MaterialInputs, false);
		}
		else if (Function)
		{
			// Fixup any references that the material function had to the function's outputs
			FixupReferencingExpressions(FunctionOutputs, OriginalOutputs, Function->GetExpressions(), MaterialInputs, false);
		}
	}

	if (bRecreateAndLinkNode)
	{
		// Check whether number of input/outputs or transient pointers have changed
		bool bUpdatedFromFunction = false;
		if (OriginalInputs.Num() != FunctionInputs.Num()
			|| OriginalOutputs.Num() != FunctionOutputs.Num()
			|| OriginalOutputs.Num() != Outputs.Num())
		{
			bUpdatedFromFunction = true;
		}
		for (int32 Index = 0; Index < OriginalInputs.Num() && !bUpdatedFromFunction; ++Index)
		{
			if (OriginalInputs[Index].ExpressionInput != FunctionInputs[Index].ExpressionInput)
			{
				bUpdatedFromFunction = true;
			}
		}
		for (int32 Index = 0; Index < OriginalOutputs.Num() && !bUpdatedFromFunction; ++Index)
		{
			if (OriginalOutputs[Index].ExpressionOutput != FunctionOutputs[Index].ExpressionOutput)
			{
				bUpdatedFromFunction = true;
			}
		}
		if (bUpdatedFromFunction)
		{
			// Recreate the pins of this node, if it has one, after Expression links are made
			UE::MaterialBuild::GetEngineHost().RecreateExpressionGraphNode(*this);
		}
	}
}

/** Fixes CurrentInput's OutputIndex, or breaks the connection if necessary. */
static void FixupReferencingInput(
	FExpressionInput* CurrentInput,
	const TArray<FFunctionExpressionOutput>& NewOutputs,
	const TArray<FFunctionExpressionOutput>& OriginalOutputs,
	UMaterialExpressionMaterialFunctionCall* FunctionExpression,
	bool bMatchByName)
{
	if (CurrentInput->Expression == FunctionExpression)
	{
		if (OriginalOutputs.IsValidIndex(CurrentInput->OutputIndex))
		{
			if (bMatchByName)
			{
				if (OriginalOutputs[CurrentInput->OutputIndex].ExpressionOutput)
				{
					CurrentInput->OutputIndex = FindOutputIndexByName(OriginalOutputs[CurrentInput->OutputIndex].ExpressionOutput->OutputName, NewOutputs);
				}
			}
			else
			{
				const FGuid OutputId = OriginalOutputs[CurrentInput->OutputIndex].ExpressionOutputId;
				CurrentInput->OutputIndex = FindOutputIndexById(OutputId, NewOutputs);
			}

			if (CurrentInput->OutputIndex == INDEX_NONE)
			{
				// The output that this input was connected to no longer exists, break the connection
				CurrentInput->Expression = nullptr;
			}
		}
		else
		{
			// The output that this input was connected to no longer exists, break the connection
			CurrentInput->OutputIndex = INDEX_NONE;
			CurrentInput->Expression = nullptr;
		}
	}
}

void UMaterialExpressionMaterialFunctionCall::FixupReferencingExpressions(
	const TArray<FFunctionExpressionOutput>& NewOutputs,
	const TArray<FFunctionExpressionOutput>& OriginalOutputs,
	TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions,
	TArray<FExpressionInput*>& MaterialInputs,
	bool bMatchByName)
{
	for (int32 ExpressionIndex = 0; ExpressionIndex < Expressions.Num(); ExpressionIndex++)
	{
		UMaterialExpression* CurrentExpression = Expressions[ExpressionIndex];
		if (CurrentExpression)
		{
			for (FExpressionInputIterator It{ CurrentExpression}; It; ++It)
			{
				FixupReferencingInput(It.Input, NewOutputs, OriginalOutputs, this, bMatchByName);
			}
		}
	}

	for (FExpressionInput* CurrentInput : MaterialInputs)
	{
		FixupReferencingInput(CurrentInput, NewOutputs, OriginalOutputs, this, bMatchByName);
	}
}

bool UMaterialExpressionMaterialFunctionCall::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	if (MaterialFunction && MaterialFunction->GetName().Contains(SearchQuery) )
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

bool UMaterialExpressionMaterialFunctionCall::DeepSearchQuery(const TCHAR* SearchQuery, bool& bInOutEmbeddedViaNode)
{
	//First check to see if this expression matches, if not then inspect the subfunction(s)
	if (Super::DeepSearchQuery(SearchQuery, bInOutEmbeddedViaNode))
	{
		return true;
	}
	else if (MaterialFunction)
	{
		for (UMaterialExpression* Expression : MaterialFunction->GetExpressions())
		{
			bInOutEmbeddedViaNode = Expression->DeepSearchQuery(SearchQuery, bInOutEmbeddedViaNode);
			if (bInOutEmbeddedViaNode)
			{
				return true;
			}
		}
	}
	return false;
}

bool UMaterialExpressionMaterialFunctionCall::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) 
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if( OutputIndex >= 0 && OutputIndex < FunctionOutputs.Num() && FunctionOutputs[OutputIndex].ExpressionOutput)
	{
		return FunctionOutputs[OutputIndex].ExpressionOutput->IsResultMaterialAttributes(0, RecursionGuard);
	}
	else
	{
		return false;
	}
}

bool UMaterialExpressionMaterialFunctionCall::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if( OutputIndex >= 0 && OutputIndex < FunctionOutputs.Num() && FunctionOutputs[OutputIndex].ExpressionOutput)
	{
		return FunctionOutputs[OutputIndex].ExpressionOutput->IsResultSubstrateMaterial(0, RecursionGuard);
	}
	else
	{
		return false;
	}
}

EMaterialValueType UMaterialExpressionMaterialFunctionCall::GetInputValueType(int32 InputIndex)
{
	if (InputIndex < FunctionInputs.Num())
	{
		if (FunctionInputs[InputIndex].ExpressionInput)
		{
			return FunctionInputs[InputIndex].ExpressionInput->GetInputValueType(0);
		}
	}
	return MCT_Unknown;
}

EMaterialValueType UMaterialExpressionMaterialFunctionCall::GetOutputValueType(int32 OutputIndex)
{
	if (OutputIndex >= 0 && OutputIndex < FunctionOutputs.Num() && FunctionOutputs[OutputIndex].ExpressionOutput)
	{
		return FunctionOutputs[OutputIndex].ExpressionOutput->GetOutputValueType(0);
	}
	return Super::GetOutputValueType(OutputIndex);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionFunctionInput
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionFunctionInput::UMaterialExpressionFunctionInput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	InputType = FunctionInput_Vector3;
	InputName = TEXT("In");

	bCollapsed = false;
}

void UMaterialExpressionFunctionInput::PostLoad()
{
	Super::PostLoad();
	ConditionallyGenerateId(false);
}

void UMaterialExpressionFunctionInput::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);
	ConditionallyGenerateId(false);
}

FExpressionInput* UMaterialExpressionFunctionInput::AddNewEffectivePreviewDuringCompile(FExpressionInput& InEffectivePreview)
{
	PushEffectivePreviewDuringCompile(new FExpressionInput(InEffectivePreview));
	return EffectivePreviewDuringCompile.Last();
}

void UMaterialExpressionFunctionInput::PushEffectivePreviewDuringCompile(FExpressionInput* InEffectivePreview)
{
	EffectivePreviewDuringCompile.Push(InEffectivePreview);
}

FExpressionInput* UMaterialExpressionFunctionInput::PopEffectivePreviewDuringCompile()
{
	return EffectivePreviewDuringCompile.IsEmpty() ? nullptr : EffectivePreviewDuringCompile.Pop();
}

void UMaterialExpressionFunctionInput::RemoveLastEffectivePreviewDuringCompile()
{
	FExpressionInput* PoppedInput = PopEffectivePreviewDuringCompile();
	if (PoppedInput)
	{
		delete PoppedInput;
	}
}

void UMaterialExpressionFunctionInput::PostEditImport()
{
	Super::PostEditImport();
	ConditionallyGenerateId(true);
}

void UMaterialExpressionFunctionInput::Build(FMaterialEmitter& Em)
{
	if (InputType == FunctionInput_Aggregate && !InputAggregate)
	{
		UE_MIR_ERROR(Em, TEXT("Function input '%s' is of type Aggregate but has no aggregate asset."), *InputName.ToString());
	}

	MIR::FValueRef OutputValue{};

	// Only an aggregate input passes the variant through. Compatibility mode: a primitive one does too, as it reads a
	// MaterialAttributes value as the attribute of the slice, see FMaterialGraph::RequestInputValue.
	const uint64 InputVariant = InputType == FunctionInput_MaterialAttributes || InputType == FunctionInput_Aggregate || Em.IsCompatibilityMode() ? Em.GetVariant() : 0;

	// When inside the scope of a function (a function call, or a layer or blend of a layer stack), find our input index
	// and fetch the value the scope provides.
	if (const UMaterialFunctionInterface* SubgraphFunction = Em.GetSubgraphFunction())
	{
		const int32 InputIndex = Em.FindSubgraphInput(this);
		if (InputIndex != INDEX_NONE)
		{
			// Fetch non-erroring; an unconnected input falls through to the Preview pin and then a type-appropriate default below (object types still error there).
			OutputValue = Em.TrySubgraphInput(InputIndex, InputVariant);
			UE_MIR_CHECK(Em, OutputValue);

			// Compatibility mode: like legacy, a connected caller pin with no value gives no value, not the preview.
			if (!OutputValue && Em.IsCompatibilityMode() && Em.IsSubgraphInputConnected(InputIndex))
			{
				return;
			}
		}
		else if (!Em.IsCompatibilityMode())
		{
			UE_MIR_ERROR(Em, TEXT("Function input '%s' not found in call '%s'."), *InputName.ToString(), *SubgraphFunction->GetName());
		}
		else if (!bUsePreviewValueAsDefault && !Preview.GetTracedInput().Expression)
		{
			// Compatibility mode: a stale call without this input falls back to the preview, like legacy, which errors only when there is none.
			UE_MIR_ERROR(Em, TEXT("Missing function input '%s'"), *InputName.ToString());
		}
	}

	// Not inside a call or no provided value. Use the preview connection or a default constant.
	if (!OutputValue)
	{
		OutputValue = Em.TryInput(&Preview, InputVariant);

		// Compatibility mode: like legacy, a connected Preview pin with no value gives no value, not the preview value.
		if (Em.IsValueMissing(&Preview, OutputValue))
		{
			return;
		}
	}

	// A user aggregate is never cast. The value must already be of the declared aggregate. With no value from the caller
	// or the Preview pin, the input takes the aggregate's attribute defaults.
	if (InputType == FunctionInput_Aggregate)
	{
		MIR::FValueRef Error;
		const MIR::FAggregate* MIRInputAggregate = Em.DeclareMaterialAggregate(InputAggregate, Error);
		UE_MIR_CHECK(Em, Error);

		OutputValue = OutputValue ? Em.CheckIsAggregate(OutputValue, MIRInputAggregate) : Em.Aggregate(MIRInputAggregate);
		UE_MIR_CHECK(Em, OutputValue);
		Em.Output(0, OutputValue);
		return;
	}

	// If a Value is available (either from the call or the preview input) cast it to our type.
	if (OutputValue)
	{
		MIR::FType Type = Em.TypeFromMaterialValue(GetInputValueType(0));

		// A MaterialAttributes input has no primitive type to widen, compatibility mode passes the value through below.
		if (OutputValue->Type.IsDouble() && Type.IsPrimitive())
		{
			// Preserve LWC scalar kind when the input value is LWC.
			Type = Type.GetPrimitive().ToScalarKind(MIR::EScalarKind::Double);
		}

		// Compatibility mode: mirror legacy ValidCast() polymorphic scalar behavior.
		// Legacy translator types most scalar-producing expressions as MCT_Float (the bitmask of Float1|2|3|4),
		// so ValidCast to MCT_FloatN is a no-op and the scalar stays scalar through the function body.
		// The MIR strict cast MIR splats scalar -> vectorN instead.
		// The different behavior can lead to downstream differences, and cause errors for MIR on legacy materials.
		const bool bSkipPolymorphicScalarCast = Em.IsCompatibilityMode() && OutputValue->Type.IsScalar() && Type.IsPrimitive() && Type.GetPrimitive().NumColumns > 1;

		// Compatibility mode: legacy ValidCast permits any source type to flow into a MaterialAttributes socket as a pass-through.
		// In strict mode we error and require explicit type matching for function inputs.
		const bool bSkipMaterialAttributesCast = Em.IsCompatibilityMode() && Em.IsMaterialAttributes(Type) && !Em.IsMaterialAttributes(OutputValue->Type);

		// A virtual texture flows into a Texture2D input as is.
		const bool bSkipVirtualTextureCast = MaterialTranslation::IsTextureKindTexture(OutputValue->Type) && Type == MIR::FType::MakeTexture2D();

		if (!bSkipMaterialAttributesCast && !bSkipPolymorphicScalarCast && !bSkipVirtualTextureCast)
		{
			OutputValue = Em.Cast(OutputValue, Type);
		}
	}
	else
	{
		switch (InputType)
		{
			case FunctionInput_Scalar:
				OutputValue = Em.ConstantFloat(PreviewValue.X);
				break;

			case FunctionInput_Vector2:
				OutputValue = Em.ConstantFloat2({ PreviewValue.X, PreviewValue.Y });
				break;

			case FunctionInput_Vector3:
				OutputValue = Em.ConstantFloat3({ PreviewValue.X, PreviewValue.Y, PreviewValue.Z });
				break;

			case FunctionInput_Vector4:
				OutputValue = Em.ConstantFloat4(PreviewValue);
				break;

			case FunctionInput_Bool:
			case FunctionInput_StaticBool:
				OutputValue = Em.ConstantBool(PreviewValue.X != 0.0f);
				break;

			case FunctionInput_MaterialAttributes:
			{
				// Like legacy, the preview value goes to EmissiveColor and the other attributes take their defaults.
				const MIR::FAttributeAssignment EmissiveColorAssignment = { *FMaterialAttributeDefinitions::GetAttributeName(MP_EmissiveColor), Em.ConstantFloat3({ PreviewValue.X, PreviewValue.Y, PreviewValue.Z }) };
				OutputValue = Em.Aggregate(Em.GetMaterialAttributesAggregate(), {}, MakeArrayView(&EmissiveColorAssignment, 1));
				break;
			}

			case FunctionInput_Substrate:
				// Legacy also sets the slab emissive to the preview value, which the default slab does not carry.
				OutputValue = MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em);
				break;

			case FunctionInput_Texture2D:
			case FunctionInput_TextureCube:
			case FunctionInput_Texture2DArray:
			case FunctionInput_VolumeTexture:
			case FunctionInput_TextureExternal:
				UE_MIR_ERROR(Em, TEXT("Function input of object type requires preview input to be provided."));
				break;

			default:
				UE_MIR_UNREACHABLE();
		}
	}

	Em.Output(0, OutputValue);
}

void UMaterialExpressionFunctionInput::PreEditChange(FProperty* PropertyAboutToChange)
{
	if (PropertyAboutToChange && PropertyAboutToChange->GetFName() == GET_MEMBER_NAME_CHECKED(UMaterialExpressionFunctionInput, InputName))
	{
		InputNameBackup = InputName;
	}
	Super::PreEditChange(PropertyAboutToChange);
}

void UMaterialExpressionFunctionInput::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, InputName))
	{
		if (Material)
		{
			for (UMaterialExpression* Expression : Material->GetEditorOnlyData()->ExpressionCollection.Expressions)
			{
				UMaterialExpressionFunctionInput* OtherFunctionInput = Cast<UMaterialExpressionFunctionInput>(Expression);
				if (OtherFunctionInput && OtherFunctionInput != this && OtherFunctionInput->InputName == InputName)
				{
					FMessageDialog::Open( EAppMsgType::Ok, NSLOCTEXT("UnrealEd", "Error_InputNamesMustBeUnique", "Function input names must be unique"));
					InputName = InputNameBackup;
					break;
				}
			}
		}
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
	UE::MaterialBuild::GetEngineHost().ForcePropertyWindowRebuild(*this);
}

void UMaterialExpressionFunctionInput::GetCaption(TArray<FString>& OutCaptions) const
{
	const static TCHAR* TypeNames[FunctionInput_MAX] =
	{
		TEXT("Scalar"),
		TEXT("Vector2"),
		TEXT("Vector3"),
		TEXT("Vector4"),
		TEXT("Texture2D"),
		TEXT("TextureCube"),
		TEXT("Texture2DArray"),
		TEXT("VolumeTexture"),
		TEXT("StaticBool"),
		TEXT("MaterialAttributes"),
		TEXT("External"),
		TEXT("Bool"),
		TEXT("Substrate"),
		TEXT("Aggregate")
	};
	check(InputType < FunctionInput_MAX);
	const UMaterialAggregate* Aggregate = GetInputAggregate();
	const FString TypeName = Aggregate ? Aggregate->GetName() : FString(TypeNames[InputType]);
	OutCaptions.Add(FString("Input ") + InputName.ToString() + TEXT(" (") + TypeName + TEXT(")"));
}

void UMaterialExpressionFunctionInput::GetExpressionToolTip(TArray<FString>& OutToolTip) 
{
	ConvertToMultilineToolTip(Description, 40, OutToolTip);
}

void UMaterialExpressionFunctionInput::ConditionallyGenerateId(bool bForce)
{
	if (bForce || !Id.IsValid())
	{
		Id = CookDeterminism::NewGuid(GetPathName(), CookDeterminism::ESeed::FunctionInput);
	}
}

UMaterialAggregate* UMaterialExpressionFunctionInput::GetInputAggregate() const
{
	return InputType == FunctionInput_Aggregate ? InputAggregate.Get() : nullptr;
}

FString UMaterialExpressionFunctionInput::GetInputTypeDisplayName(EFunctionInputType InputType)
{
	static const UEnum* FunctionInputEnum = StaticEnum<EFunctionInputType>();
	return FunctionInputEnum->GetDisplayNameTextByValue((int64)InputType).ToString();
}

EMaterialValueType UMaterialExpressionFunctionInput::GetMaterialTypeFromInputType(EFunctionInputType InputType)
{
	static_assert(FunctionInput_MAX == EXPECTED_NUM_INPUT_TYPES, "Number of expected Function Input types is incorrect. Need to update");
	switch (InputType)
	{
	case FunctionInput_Scalar:
		return MCT_Float;
	case FunctionInput_Vector2:
		return MCT_Float2;
	case FunctionInput_Vector3:
		return MCT_Float3;
	case FunctionInput_Vector4:
		return MCT_Float4;
	case FunctionInput_Texture2D:
		return MCT_Texture2D;
	case FunctionInput_TextureCube:
		return MCT_TextureCube;
	case FunctionInput_Texture2DArray:
		return MCT_Texture2DArray;
	case FunctionInput_TextureExternal:
		return MCT_TextureExternal;
	case FunctionInput_VolumeTexture:
		return MCT_VolumeTexture;
	case FunctionInput_StaticBool:
		return MCT_StaticBool;
	case FunctionInput_Bool:
		return MCT_Bool;
	case FunctionInput_MaterialAttributes:
		return MCT_MaterialAttributes;
	case FunctionInput_Substrate:
		return MCT_Substrate;
	case FunctionInput_Aggregate:
		// A user aggregate has no material value type. MCT_Unknown lets it connect like the pins of UMaterialExpressionAggregate.
		return MCT_Unknown;
	default:
		return MCT_Unknown;
	}
}

EFunctionInputType UMaterialExpressionFunctionInput::GetInputTypeFromMaterialType(EMaterialValueType MaterialType)
{
	static_assert(FunctionInput_MAX == EXPECTED_NUM_INPUT_TYPES, "Number of expected Function Input types is incorrect. Need to update");
	switch (MaterialType)
	{
	case MCT_Float:
	case MCT_Float1:
		return FunctionInput_Scalar;
	case MCT_Float2:
		return FunctionInput_Vector2;
	case MCT_Float3:
		return FunctionInput_Vector3;
	case MCT_Float4:
		return FunctionInput_Vector4;
	case MCT_Texture:
	case MCT_Texture2D:
		return FunctionInput_Texture2D;
	case MCT_TextureCube:
		return FunctionInput_TextureCube;
	case MCT_Texture2DArray:
		return FunctionInput_Texture2DArray;
	case MCT_TextureExternal:
		return FunctionInput_TextureExternal;
	case MCT_VolumeTexture:
		return FunctionInput_VolumeTexture;
	case MCT_StaticBool:
		return FunctionInput_StaticBool;
	case MCT_Bool:
		return FunctionInput_Bool;
	case MCT_MaterialAttributes:
		return FunctionInput_MaterialAttributes;
	case MCT_Substrate:
		return FunctionInput_Substrate;
	default:
		return FunctionInput_MAX;
	}
}

void UMaterialExpressionFunctionInput::ValidateName()
{
	if (Material)
	{
		int32 InputNameIndex = 1;
		bool bResultNameIndexValid = true;
		FName PotentialInputName;

		// Find an available unique name
		do 
		{
			PotentialInputName = InputName;
			if (InputNameIndex != 1)
			{
				PotentialInputName.SetNumber(InputNameIndex);
			}

			bResultNameIndexValid = true;
			for (UMaterialExpression* Expression : Material->GetEditorOnlyData()->ExpressionCollection.Expressions)
			{
				UMaterialExpressionFunctionInput* OtherFunctionInput = Cast<UMaterialExpressionFunctionInput>(Expression);
				if (OtherFunctionInput && OtherFunctionInput != this && OtherFunctionInput->InputName == PotentialInputName)
				{
					bResultNameIndexValid = false;
					break;
				}
			}

			InputNameIndex++;
		} 
		while (!bResultNameIndexValid);

		InputName = PotentialInputName;
	}
}

bool UMaterialExpressionFunctionInput::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if( FunctionInput_MaterialAttributes == InputType )
	{
		return true;
	}
	else
	{
		return false;
	}
}

bool UMaterialExpressionFunctionInput::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	bool bResult = false;
	if (FunctionInput_Substrate == InputType)
	{
		bResult = true;
	}
	else if(IsResultMaterialAttributes(OutputIndex, RecursionGuard))
	{
		FExpressionInput* LocalPreviewDuringCompile = PopEffectivePreviewDuringCompile();
		if (LocalPreviewDuringCompile && LocalPreviewDuringCompile->GetTracedInput().Expression)
		{
			bResult = LocalPreviewDuringCompile->GetTracedInput().Expression->IsResultSubstrateMaterial(LocalPreviewDuringCompile->OutputIndex, RecursionGuard);
		}
		else if(bUsePreviewValueAsDefault)
		{
			if (Preview.Expression)
			{
				bResult = Preview.Expression->IsResultSubstrateMaterial(Preview.OutputIndex, RecursionGuard);
			}
			else
			{
				//Ensure default values force slab generation for MA type inputs.
				bResult = true;
			}
		}

		if (LocalPreviewDuringCompile)
		{
			PushEffectivePreviewDuringCompile(LocalPreviewDuringCompile);
		}
	}
	return bResult;
}

FSubstrateOperator* UMaterialExpressionFunctionInput::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	FSubstrateOperator* SlabOperator = nullptr;
	if (IsResultSubstrateMaterial(OutputIndex, {}))
	{
		FExpressionInput* LocalPreviewDuringCompile = PopEffectivePreviewDuringCompile();
		if (LocalPreviewDuringCompile && LocalPreviewDuringCompile->GetTracedInput().Expression)
		{
			// Backup EffectivePreviewDuringCompile which will be modified by UnlinkFromCaller and LinkIntoCaller of any potential chained function calls to the same function
			FExpressionInput LocalPreviewTracedInput = LocalPreviewDuringCompile->GetTracedInput();
			SlabOperator = LocalPreviewTracedInput.Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, LocalPreviewTracedInput.OutputIndex);
		}
		else if(Preview.Expression && bUsePreviewValueAsDefault)
		{
			SlabOperator = Preview.Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, Preview.OutputIndex);
		}

		if (LocalPreviewDuringCompile)
		{
			PushEffectivePreviewDuringCompile(LocalPreviewDuringCompile);
		}
	}

	// If we are parsing for a material function input we always needs to return a default valid BSDF operator at least 
	// If the material requires an input then the UI will force the user to proviced one.
	// If this is not the case however, we need to compile a default material to compile the shader, or to preview the material function.
	if(!SlabOperator)
	{
		SlabOperator = &SubstrateTranslatorData.SubstrateGetDefaultBSDFOperator(this->MaterialExpressionGuid, Parent);
	}
	return SlabOperator;
}

EMaterialValueType UMaterialExpressionFunctionInput::GetInputValueType(int32 InputIndex)
{
	return GetMaterialTypeFromInputType(InputType);
}

EMaterialValueType UMaterialExpressionFunctionInput::GetOutputValueType(int32 OutputIndex)
{
	return GetInputValueType(0);
}

bool UMaterialExpressionFunctionInput::IsAllowedIn(const UObject* MaterialOrFunction) const
{
	return MaterialOrFunction && MaterialOrFunction->IsA<UMaterialFunction>() && Super::IsAllowedIn(MaterialOrFunction);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionFunctionOutput
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionFunctionOutput::UMaterialExpressionFunctionOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputs = false;

	OutputName = TEXT("Result");

	bCollapsed = false;
}

void UMaterialExpressionFunctionOutput::PostLoad()
{
	Super::PostLoad();
	ConditionallyGenerateId(false);
}

void UMaterialExpressionFunctionOutput::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);
	// Ideally we would like to regenerate the Id here, but this is used when propagating 
	// To the preview material function when editing a material function and back
	// So instead we regenerate the Id when copy pasting in the material editor, see PostEditImport
	ConditionallyGenerateId(false);
}

void UMaterialExpressionFunctionOutput::PostEditImport()
{
	Super::PostEditImport();
	ConditionallyGenerateId(true);
}

void UMaterialExpressionFunctionOutput::PreEditChange(FProperty* PropertyAboutToChange)
{
	if (PropertyAboutToChange && PropertyAboutToChange->GetFName() == GET_MEMBER_NAME_CHECKED(UMaterialExpressionFunctionOutput, OutputName))
	{
		OutputNameBackup = OutputName;
	}
	Super::PreEditChange(PropertyAboutToChange);
}

void UMaterialExpressionFunctionOutput::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(UMaterialExpressionFunctionOutput, OutputName))
	{
		if (Material)
		{
			for (UMaterialExpression* Expression : Material->GetEditorOnlyData()->ExpressionCollection.Expressions)
			{
				UMaterialExpressionFunctionOutput* OtherFunctionOutput = Cast<UMaterialExpressionFunctionOutput>(Expression);
				if (OtherFunctionOutput && OtherFunctionOutput != this && OtherFunctionOutput->OutputName == OutputName)
				{
					FMessageDialog::Open( EAppMsgType::Ok, NSLOCTEXT("UnrealEd", "Error_OutputNamesMustBeUnique", "Function output names must be unique"));
					OutputName = OutputNameBackup;
					break;
				}
			}
		}
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionFunctionOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	FString Caption = FString("Output ") + OutputName.ToString();
	if (OutputAggregate)
	{
		Caption += TEXT(" (") + OutputAggregate->GetName() + TEXT(")");
	}
	OutCaptions.Add(MoveTemp(Caption));
}

void UMaterialExpressionFunctionOutput::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef Value = Em.Input(&A);
	if (!Value)
	{
		return;
	}

	if (OutputAggregate)
	{
		MIR::FValueRef Error;
		const MIR::FAggregate* MIROutputAggregate = Em.DeclareMaterialAggregate(OutputAggregate, Error);
		UE_MIR_CHECK(Em, Error);
		Value = Em.CheckIsAggregate(Value, MIROutputAggregate);
		UE_MIR_CHECK(Em, Value);
	}

	// Precision markup for a function's output is authored on the MaterialFunctionCall node in the parent material,
	// which passes it to the scope it declares. Add a precision cast if present, so precision changes will only
	// affect the given instance of the material function output, and not all usages.
	const MIR::EPrecisionFlags CallPrecision = Em.GetSubgraphOutputPrecision();
	if (CallPrecision != MIR::EPrecisionFlags::None && !Value->IsConstant() && !Value->HasFlags(MIR::EValueFlags::Uniform))
	{
		Value = Em.PrecisionCast(Value, CallPrecision);
	}

	Em.Output(0, Value);
}

void UMaterialExpressionFunctionOutput::GetExpressionToolTip(TArray<FString>& OutToolTip) 
{
	ConvertToMultilineToolTip(Description, 40, OutToolTip);
}

EMaterialValueType UMaterialExpressionFunctionOutput::GetInputValueType(int32 InputIndex)
{
	// Acceptable types for material function outputs
	return static_cast<EMaterialValueType>(MCT_Float | MCT_MaterialAttributes | MCT_Substrate);
}

EMaterialValueType UMaterialExpressionFunctionOutput::GetOutputValueType(int32 OutputIndex)
{
	if (OutputAggregate)
	{
		// A user aggregate has no material value type. Without this the unknown input type falls back to the float default.
		return MCT_Unknown;
	}

	const EMaterialValueType RealInputValueType = UE::Materials::GetRealInputValueType(A);

	if (RealInputValueType != MCT_Unknown)
	{
		return RealInputValueType;
	}

	return Super::GetOutputValueType(OutputIndex);
}

void UMaterialExpressionFunctionOutput::ConditionallyGenerateId(bool bForce)
{
	if (bForce || !Id.IsValid())
	{
		Id = CookDeterminism::NewGuid(GetPathName(), CookDeterminism::ESeed::FunctionOutput);
	}
}

void UMaterialExpressionFunctionOutput::ValidateName()
{
	if (Material)
	{
		int32 OutputNameIndex = 1;
		bool bResultNameIndexValid = true;
		FName PotentialOutputName;

		// Find an available unique name
		do 
		{
			PotentialOutputName = OutputName;
			if (OutputNameIndex != 1)
			{
				PotentialOutputName.SetNumber(OutputNameIndex);
			}

			bResultNameIndexValid = true;
			for (UMaterialExpression* Expression : Material->GetEditorOnlyData()->ExpressionCollection.Expressions)
			{
				UMaterialExpressionFunctionOutput* OtherFunctionOutput = Cast<UMaterialExpressionFunctionOutput>(Expression);
				if (OtherFunctionOutput && OtherFunctionOutput != this && OtherFunctionOutput->OutputName == PotentialOutputName)
				{
					bResultNameIndexValid = false;
					break;
				}
			}

			OutputNameIndex++;
		} 
		while (!bResultNameIndexValid);

		OutputName = PotentialOutputName;
	}
}

bool UMaterialExpressionFunctionOutput::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	// If there is a loop anywhere in this expression's inputs then we can't risk checking them
	if( A.GetTracedInput().Expression )
	{
		return A.Expression->IsResultMaterialAttributes(A.OutputIndex, RecursionGuard);
	}
	else
	{
		return false;
	}
}

bool UMaterialExpressionFunctionOutput::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	// If there is a loop anywhere in this expression's inputs then we can't risk checking them
	if( A.GetTracedInput().Expression )
	{
		return A.Expression->IsResultSubstrateMaterial(A.OutputIndex, RecursionGuard);
	}
	else
	{
		return false;
	}
}

void UMaterialExpressionFunctionOutput::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	// If there is a loop anywhere in this expression's inputs then we can't risk checking them
	if( A.GetTracedInput().Expression )
	{
		A.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, A.OutputIndex);
	}
}

FSubstrateOperator* UMaterialExpressionFunctionOutput::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	if (A.GetTracedInput().Expression)
	{
		return A.Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, A.OutputIndex);
	}
	return nullptr;
}

bool UMaterialExpressionFunctionOutput::IsAllowedIn(const UObject* MaterialOrFunction) const
{
	return MaterialOrFunction && MaterialOrFunction->IsA<UMaterialFunction>() && Super::IsAllowedIn(MaterialOrFunction);
}
#endif // WITH_EDITOR
