// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The composite expression and its pin bases. They have no translation of their own: the inputs around a composite connect
// to the reroute expressions behind its pins.

#if WITH_EDITOR

#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionComposite.h"
#include "Materials/MaterialExpressionPinBase.h"
#include "Materials/MaterialExpressionReroute.h"
#include "MaterialShared.h"
#include "UObject/UnrealType.h"

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionComposite
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionComposite::UMaterialExpressionComposite(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	SubgraphName = "Collapsed Nodes";

#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;
	Outputs.Reset();
#endif
}

TArray<UMaterialExpressionReroute*> UMaterialExpressionComposite::GetCurrentReroutes() const
{
	TArray<UMaterialExpressionReroute*> RerouteExpressions;
	if (InputExpressions)
	{
		for (const FCompositeReroute& InputReroute : InputExpressions->ReroutePins)
		{
			RerouteExpressions.Add(InputReroute.Expression);
		}
	}
	if (OutputExpressions)
	{
		for (const FCompositeReroute& OutputReroute : OutputExpressions->ReroutePins)
		{
			RerouteExpressions.Add(OutputReroute.Expression);
		}
	}
	return RerouteExpressions;
}

void UMaterialExpressionComposite::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	UE::MaterialBuild::GetEngineHost().RenameCompositeGraph(*this, SubgraphName);

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

FString UMaterialExpressionComposite::GetEditableName() const
{
	return SubgraphName;
}

void UMaterialExpressionComposite::SetEditableName(const FString& NewName)
{
	SubgraphName = NewName;

	UE::MaterialBuild::GetEngineHost().RenameCompositeGraph(*this, SubgraphName);
}

/** Gives each pin's reroute expression the pin's name and returns the reroute outputs, in pin order. */
static TArray<FExpressionOutput, TInlineAllocator<8>> GetReroutePinOutputs(TConstArrayView<FCompositeReroute> ReroutePins)
{
	TArray<FExpressionOutput, TInlineAllocator<8>> PinOutputs;
	PinOutputs.Reserve(ReroutePins.Num());
	for (const FCompositeReroute& ReroutePin : ReroutePins)
	{
		if (ReroutePin.Expression)
		{
			FExpressionOutput& RerouteOutput = ReroutePin.Expression->GetOutputs()[0];
			if (!RerouteOutput.OutputName.IsEqual(ReroutePin.Name, ENameCase::CaseSensitive))
			{
				RerouteOutput.OutputName = ReroutePin.Name;
			}
			PinOutputs.Add(RerouteOutput);
		}
	}
	return PinOutputs;
}

TArray<FExpressionOutput>& UMaterialExpressionComposite::GetOutputs()
{
	// OutputExpressions may be null if we are using the default object
	TConstArrayView<FCompositeReroute> OutputPins;
	if (OutputExpressions)
	{
		OutputPins = OutputExpressions->ReroutePins;
	}
	UE::Materials::SetExpressionOutputs(Outputs, GetReroutePinOutputs(OutputPins));
	return Outputs;
}

TArrayView<FExpressionInput*> UMaterialExpressionComposite::GetInputsView()
{
	// InputExpressions may be null if we are using the default object
	CachedInputs.Empty();
	if (InputExpressions)
	{
		CachedInputs.Reserve(InputExpressions->ReroutePins.Num());
		for (const FCompositeReroute& ReroutePin : InputExpressions->ReroutePins)
		{
			if (ReroutePin.Expression)
			{
				CachedInputs.Add(ReroutePin.Expression->GetInput(0));
			}
		}
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionComposite::GetInput(int32 InputIndex)
{
	if (InputExpressions && InputExpressions->ReroutePins.IsValidIndex(InputIndex))
	{
		if (InputExpressions->ReroutePins[InputIndex].Expression)
		{
			return InputExpressions->ReroutePins[InputIndex].Expression->GetInput(0);
		}
	}

	return nullptr;
}

FName UMaterialExpressionComposite::GetInputName(int32 InputIndex) const
{
	if (InputExpressions && InputExpressions->ReroutePins.IsValidIndex(InputIndex))
	{
		return InputExpressions->ReroutePins[InputIndex].Name;
	}

	return FName();
}

EMaterialValueType UMaterialExpressionComposite::GetInputValueType(int32 InputIndex)
{
	if (InputExpressions && InputExpressions->ReroutePins.IsValidIndex(InputIndex))
	{
		return InputExpressions->ReroutePins[InputIndex].Expression->GetInputValueType(0);
	}

	check(false);
	return MCT_Float;
}

EMaterialValueType UMaterialExpressionComposite::GetOutputValueType(int32 OutputIndex)
{
	if (OutputExpressions && OutputExpressions->ReroutePins.IsValidIndex(OutputIndex))
	{
		return OutputExpressions->ReroutePins[OutputIndex].Expression->GetOutputValueType(0);
	}

	check(false);
	return MCT_Float;
}

bool UMaterialExpressionComposite::IsExpressionConnected(FExpressionInput* Input, int32 OutputIndex)
{
	if (Input && OutputExpressions && OutputExpressions->ReroutePins.IsValidIndex(OutputIndex))
	{
		return OutputExpressions->ReroutePins[OutputIndex].Expression == Input->Expression;
	}

	return false;
}

void UMaterialExpressionComposite::ConnectExpression(FExpressionInput* Input, int32 OutputIndex)
{
	OutputExpressions->ReroutePins[OutputIndex].Expression->ConnectExpression(Input, 0);
}

void UMaterialExpressionComposite::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(SubgraphName);
}

bool UMaterialExpressionComposite::Modify(bool bAlwaysMarkDirty)
{
	// Modify pin bases so they can update the compilation graph
	if (InputExpressions)
	{
		InputExpressions->ModifyAsSubObject(bAlwaysMarkDirty);
	}

	if (OutputExpressions)
	{
		OutputExpressions->ModifyAsSubObject(bAlwaysMarkDirty);
	}

	return ModifyCompositeOnly(bAlwaysMarkDirty);
}

bool UMaterialExpressionComposite::ModifyCompositeOnly(bool bAlwaysMarkDirty)
{
	return Super::Modify(bAlwaysMarkDirty);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPinBase
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionPinBase::UMaterialExpressionPinBase(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
}

void UMaterialExpressionPinBase::DeleteReroutePins()
{
	Modify();
	for (FCompositeReroute& Reroute : ReroutePins)
	{
		if (Reroute.Expression)
		{
			Reroute.Expression->Modify();
			Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(Reroute.Expression);
			Reroute.Expression->MarkAsGarbage();
		}
		else
		{
			Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(Reroute.Expression);
		}
	}
	ReroutePins.Empty();
}

void UMaterialExpressionPinBase::PreEditChange(FProperty* PropertyAboutToChange)
{
	Super::PreEditChange(PropertyAboutToChange);

	if (SubgraphExpression)
	{
		SubgraphExpression->Modify();
	}

	PreEditRereouteExpresions.Empty();
	for (const FCompositeReroute& Reroute : ReroutePins)
	{
		PreEditRereouteExpresions.Add(Reroute.Expression);
	}
}

void UMaterialExpressionPinBase::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.MemberProperty && Material && SubgraphExpression)
	{
		// The reroutes follow the pin list only when a graph shows both expressions, because the graph also clears the inputs
		// that read a removed reroute.
		UE::MaterialBuild::GetEngineHost().EditExpressionGraphNodes(*Material, { this, SubgraphExpression }, [this, &PropertyChangedEvent]
		{
			Modify();
			Material->Modify();
			Material->GetEditorOnlyData()->Modify();

			if (PropertyChangedEvent.ChangeType == EPropertyChangeType::ArrayAdd || PropertyChangedEvent.ChangeType == EPropertyChangeType::Duplicate)
			{
				uint32 AddedRerouteIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.Property);
				FCompositeReroute& AddedReroute = ReroutePins[AddedRerouteIndex];

				AddedReroute.Expression = NewObject<UMaterialExpressionReroute>(GetOuter(), UMaterialExpressionReroute::StaticClass(), NAME_None, RF_Transactional);
				AddedReroute.Expression->SubgraphExpression = SubgraphExpression;
				AddedReroute.Expression->Material = Material;
				AddedReroute.Name = AddedReroute.Name.IsNone() ? FName(FString::Printf(TEXT("Pin %u"), AddedRerouteIndex + 1)) : AddedReroute.Name;

				Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(AddedReroute.Expression);
			}
			else if (PropertyChangedEvent.ChangeType == EPropertyChangeType::ArrayRemove)
			{
				uint32 RemovedRerouteIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.Property);
				UMaterialExpression* RemovedReroute = PreEditRereouteExpresions[RemovedRerouteIndex];

				if (RemovedReroute)
				{
					RemovedReroute->Modify();
					Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(RemovedReroute);
					RemovedReroute->MarkAsGarbage();
				}
				else
				{
					Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(RemovedReroute);
				}
			}
			else if (PropertyChangedEvent.ChangeType == EPropertyChangeType::ArrayClear)
			{
				for (UMaterialExpressionReroute* RemovedReroute : PreEditRereouteExpresions)
				{
					if (RemovedReroute)
					{
						RemovedReroute->Modify();
						Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(RemovedReroute);
						RemovedReroute->MarkAsGarbage();
					}
					else
					{
						Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(RemovedReroute);
					}
				}
			}
		});
	}

	PreEditRereouteExpresions.Empty();
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (Material && Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().Expressions.Remove(nullptr))
	{
		UE_LOGF(LogMaterial, Warning, "Null expressions detected in material expressions list after execution of UMaterialExpressionPinBase::PostEditChangeProperty.");
	}
}

TArray<FExpressionOutput>& UMaterialExpressionPinBase::GetOutputs()
{
	// Re-compute output expressions, since we can and do change via code.
	if (PinDirection == EGPD_Output)
	{
		UE::Materials::SetExpressionOutputs(Outputs, GetReroutePinOutputs(ReroutePins));
	}
	return Outputs;
}

TArrayView<FExpressionInput*> UMaterialExpressionPinBase::GetInputsView()
{
	CachedInputs.Empty();
	if (PinDirection == EGPD_Input)
	{
		CachedInputs.Reserve(ReroutePins.Num());
		for (const FCompositeReroute& ReroutePin : ReroutePins)
		{
			if (ReroutePin.Expression)
			{
				CachedInputs.Add(ReroutePin.Expression->GetInput(0));
			}
		}
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionPinBase::GetInput(int32 InputIndex)
{
	if (PinDirection == EGPD_Input)
	{
		if (InputIndex >= 0 && InputIndex < ReroutePins.Num())
		{
			if (ReroutePins[InputIndex].Expression)
			{
				return ReroutePins[InputIndex].Expression->GetInput(0);
			}
		}
	}

	return nullptr;
}

FName UMaterialExpressionPinBase::GetInputName(int32 InputIndex) const
{
	if (PinDirection == EGPD_Input)
	{
		if (InputIndex >= 0 && InputIndex < ReroutePins.Num())
		{
			return ReroutePins[InputIndex].Name;
		}
	}

	return FName();
}

EMaterialValueType UMaterialExpressionPinBase::GetInputValueType(int32 InputIndex)
{
	if (InputIndex >= 0 && InputIndex < ReroutePins.Num())
	{
		return PinDirection == EGPD_Input ? ReroutePins[InputIndex].Expression->GetInputValueType(0) : MCT_Float;
	}

	check(false);
	return MCT_Float;
}

EMaterialValueType UMaterialExpressionPinBase::GetOutputValueType(int32 OutputIndex)
{
	if (OutputIndex >= 0 && OutputIndex < ReroutePins.Num())
	{
		return PinDirection == EGPD_Output ? ReroutePins[OutputIndex].Expression->GetOutputValueType(0) : MCT_Float;
	}

	check(false);
	return MCT_Float;
}

bool UMaterialExpressionPinBase::IsExpressionConnected(FExpressionInput* Input, int32 OutputIndex)
{
	if (PinDirection == EGPD_Output && Input && OutputIndex >= 0 && OutputIndex < ReroutePins.Num())
	{
		return ReroutePins[OutputIndex].Expression == Input->Expression;
	}

	return false;
}

void UMaterialExpressionPinBase::ConnectExpression(FExpressionInput* Input, int32 OutputIndex)
{
	if (PinDirection == EGPD_Output && Input && OutputIndex >= 0 && OutputIndex < ReroutePins.Num())
	{
		ReroutePins[OutputIndex].Expression->ConnectExpression(Input, 0);
	}
}

void UMaterialExpressionPinBase::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(PinDirection == EGPD_Output ? "Input" : "Output");
}

bool UMaterialExpressionPinBase::Modify(bool bAlwaysMarkDirty)
{
	if (UMaterialExpressionComposite* Composite = Cast<UMaterialExpressionComposite>(SubgraphExpression))
	{
		Composite->ModifyCompositeOnly(bAlwaysMarkDirty);
	}
	return ModifyAsSubObject(bAlwaysMarkDirty);
}

bool UMaterialExpressionPinBase::ModifyAsSubObject(bool bAlwaysMarkDirty)
{
	// Modify reroute pins so they can update the compilation graph
	for (const FCompositeReroute& ReroutePin : ReroutePins)
	{
		// Reroute pin can not have an expression if just adding new pin.
		if (ReroutePin.Expression)
		{
			ReroutePin.Expression->Modify(bAlwaysMarkDirty);
		}
	}

	return Super::Modify(bAlwaysMarkDirty);
}

#endif // WITH_EDITOR
