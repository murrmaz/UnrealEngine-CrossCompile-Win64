// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The aggregate expression class. It has no legacy translation.

#if WITH_EDITOR

#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialExpressionAggregate.h"
#include "Materials/MaterialExpressionPinRemap.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIREmitter.h"
#include "UObject/UnrealType.h"

using MIR::FValueRef;

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionAggregate
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionAggregate::UMaterialExpressionAggregate(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Empty();
	Outputs.Emplace();
}

const UMaterialAggregate* UMaterialExpressionAggregate::GetAggregate() const
{
	switch (Kind)
	{
		case EMaterialExpressionMakeAggregateKind::MaterialAttributes: return MaterialAttributesAggregate::Get();
		case EMaterialExpressionMakeAggregateKind::UserDefined: return UserAggregate;
		default: checkNoEntry(); return nullptr;
	}
}

const FMaterialAggregateAttribute* UMaterialExpressionAggregate::GetAggregateAttribute(int32 Index) const
{
	check(Index >= 0);
	if (const UMaterialAggregate* Aggregate = GetAggregate())
	{
		if (Index < Aggregate->Attributes.Num())
		{
			return &Aggregate->Attributes[Index];
		}
	}
	return nullptr;
}

static bool IsAggregateAttributeEnabled(const UMaterial* Material, const UMaterialAggregate* Aggregate, int AttributeIndex, const TArray<FName>& UsedAttributeNames)
{
	// Expressions in material functions have no material, and edits made without a graph node can reach here
	if (Aggregate == MaterialAttributesAggregate::Get() && Material)
	{
		EMaterialProperty Property = MaterialAttributesAggregate::AttributeIndexToMaterialProperty(AttributeIndex);
		if (Property <= MP_CustomizedUVs7 && Property >= MP_CustomizedUVs0 + Material->NumCustomizedUVs)
		{
			return false;
		}
	}
	if (UsedAttributeNames.Contains(Aggregate->Attributes[AttributeIndex].Name))
	{
		return false;
	}
	return true;
}

TArray<FString> UMaterialExpressionAggregate::GetPossibleAttributeNames() const
{
	TArray<FString> Values;
	if (const UMaterialAggregate* Aggregate = GetAggregate())
	{
		for (int32 i = 0; i < Aggregate->Attributes.Num(); ++i)
		{
			if (IsAggregateAttributeEnabled(Material, Aggregate, i, AttributeNames))
			{
				Values.Add(Aggregate->Attributes[i].Name.ToString());
			}
		}
	}
	return Values;
}

void UMaterialExpressionAggregate::GetCaption(TArray<FString>& OutCaptions) const
{
	const UMaterialAggregate* Aggregate = GetAggregate();
	if (Aggregate)
	{
		OutCaptions.Add(*Aggregate->GetName());
	}
	else
	{
		OutCaptions.Add(TEXT("Aggregate"));
	}
}

FExpressionInput* UMaterialExpressionAggregate::GetInput(int32 InputIndex)
{
	check(InputIndex >= 0);
	if (InputIndex == 0)
	{
		return &PrototypeInput;
	}

	InputIndex -= 1;
	return InputIndex < Entries.Num() ? &Entries[InputIndex].Input : nullptr;
}

FName UMaterialExpressionAggregate::GetInputName(int32 InputIndex) const
{
	check(InputIndex >= 0);
	if (InputIndex == 0)
	{
		if (const UMaterialAggregate* Aggregate = GetAggregate())
		{
			return *GetAggregate()->GetName();
		}
		return NAME_None;
	}

	InputIndex -= 1;
	return InputIndex < AttributeNames.Num() ? AttributeNames[InputIndex] : NAME_None;
}

static EMaterialValueType GetPinValueType(const UMaterialExpressionAggregate* Expr, int32 PinIndex)
{
	check(PinIndex >= 0);
	if (PinIndex == 0)
	{
		return Expr->GetAggregate() == MaterialAttributesAggregate::Get() ? MCT_MaterialAttributes : MCT_Unknown;
	}

	const int32 EntryIndex = PinIndex - 1;
	if (!Expr->Entries.IsValidIndex(EntryIndex))
	{
		return MCT_Unknown;
	}

	// Pins follow the selected attributes, not the aggregate's attribute order. The index is negative when the name is no longer in the aggregate.
	const int32 AttributeIndex = Expr->Entries[EntryIndex].AttributeIndex;
	if (AttributeIndex < 0)
	{
		return MCT_Unknown;
	}

	if (const FMaterialAggregateAttribute* Attribute = Expr->GetAggregateAttribute(AttributeIndex))
	{
		return UE::MaterialAggregate::ToMaterialValueType(*Attribute);
	}
	return MCT_Unknown;
}

EMaterialValueType UMaterialExpressionAggregate::GetInputValueType(int32 InputIndex)
{
	return GetPinValueType(this, InputIndex);
}

EMaterialValueType UMaterialExpressionAggregate::GetOutputValueType(int32 OutputIndex)
{
	return GetPinValueType(this, OutputIndex);
}

bool UMaterialExpressionAggregate::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return GetOutputValueType(OutputIndex) == MCT_MaterialAttributes;
}

void UMaterialExpressionAggregate::PreEditChange(FProperty* PropertyAboutToChange)
{
	PreEditData.Aggregate = GetAggregate();
	PreEditData.AttributeNames = AttributeNames;
	PreEditData.Entries = Entries;

	// Records this node for undo, along with the expressions reading it that PostEditChangeProperty updates
	Super::PreEditChange(PropertyAboutToChange);
}

static FName PickAvailableAttribute(const UMaterial* Material, const UMaterialAggregate* Aggregate, const TArray<FName>& AttributeNames)
{
	if (Aggregate)
	{
		for (int i = 0; i < Aggregate->Attributes.Num(); ++i)
		{
			if (IsAggregateAttributeEnabled(Material, Aggregate, i, AttributeNames))
			{
				return Aggregate->Attributes[i].Name;
			}
		}
	}
	return {};
}

void UMaterialExpressionAggregate::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Entries and outputs must stay in sync with AttributeNames even without a graph node, e.g. when a script edits a material that isn't open in the material editor
	const FName MemberPropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, Kind) &&
		MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, UserAggregate) &&
		MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, AttributeNames))
	{
		Super::PostEditChangeProperty(PropertyChangedEvent);
		return;
	}

	// Assets saved after script edits made without a graph node can have entries and outputs out of sync
	if (Entries.Num() != PreEditData.AttributeNames.Num() || Outputs.Num() != PreEditData.AttributeNames.Num() + 1)
	{
		Entries.SetNum(PreEditData.AttributeNames.Num());
		Outputs.SetNum(PreEditData.AttributeNames.Num() + 1);
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	const UMaterialAggregate* Aggregate = GetAggregate();

	// If the underlying aggregate asset changed, reset all attribute selections
	if (PreEditData.Aggregate != Aggregate)
	{
		AttributeNames.Empty();
	}

	// Entries added from the details panel are empty, so pick an attribute for them. Drop attributes the aggregate doesn't have, e.g. set by a script.
	for (int32 i = 0; i < AttributeNames.Num(); )
	{
		if (AttributeNames[i] == NAME_None)
		{
			AttributeNames[i] = PickAvailableAttribute(Material, Aggregate, AttributeNames);
		}
		if (!Aggregate || UE::MaterialAggregate::FindAttributeIndexByName(*Aggregate, AttributeNames[i]) == INDEX_NONE)
		{
			AttributeNames.RemoveAt(i);
			continue;
		}
		++i;
	}
	UE::MaterialBuild::RemoveAddedRepeatedAttributes(this, AttributeNames, PreEditData.AttributeNames);

	// Pins follow their attribute, so connections stay on the same attribute when scripts add, remove or reorder several attributes at once
	if (PreEditData.Aggregate != Aggregate || AttributeNames != PreEditData.AttributeNames)
	{
		const int32 EditedAttributeIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.MemberProperty);
		TArray<int32> NewToOldPin;
		TArray<int32> OldToNewPin;
		UE::MaterialBuild::MatchAttributePins(AttributeNames, PreEditData.AttributeNames, EditedAttributeIndex, NewToOldPin, OldToNewPin);

		UE::MaterialBuild::RemapPinItems(Entries, NewToOldPin, 1);
		UE::MaterialBuild::RemapPinItems(Outputs, NewToOldPin, 0);
		UE::MaterialBuild::RemapInputsReadingOutputs(this, OldToNewPin);

		UE::MaterialBuild::GetEngineHost().RemapExpressionGraphPins(*this, OldToNewPin, /*bInputPins*/ true, /*bOutputPins*/ true);
	}

	// Update each entry's index to match the aggregate's attribute ordering. Without an aggregate, AttributeNames is empty.
	if (Aggregate)
	{
		for (int i = 0; i < AttributeNames.Num(); ++i)
		{
			Entries[i].AttributeIndex = UE::MaterialAggregate::FindAttributeIndexByName(*Aggregate, AttributeNames[i]);
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionAggregate::Build(FMaterialEmitter& Em)
{
	// Get the material aggregate definition.
	const UMaterialAggregate* Aggregate = GetAggregate();
	if (!Aggregate)
	{
		UE_MIR_ERROR(Em, TEXT("Unspecified material aggregate."));
	}

	FValueRef Error;
	const MIR::FAggregate* MIRAggregate = Em.DeclareMaterialAggregate(Aggregate, Error);
	UE_MIR_CHECK(Em, Error);

	// The entries keep the index their attribute had when this node was edited. The aggregate can have fewer attributes by now.
	for (int32 EntryIndex = 0; EntryIndex < Entries.Num(); ++EntryIndex)
	{
		if (!Aggregate->Attributes.IsValidIndex(Entries[EntryIndex].AttributeIndex))
		{
			UE_MIR_ERROR(Em, TEXT("Attribute `%s` of material aggregate `%s` was moved or removed. Select the attributes of this node again."), *GetInputName(EntryIndex + 1).ToString(), *Aggregate->GetName());
		}
	}

	// Read the aggregate prototype value, if present, and make sure it is of the right type.
	FValueRef Prototype = Em.CheckIsAggregate(Em.TryInput(&PrototypeInput), MIRAggregate);
	UE_MIR_CHECK(Em, Prototype);

	// Collect the attribute assignments from the input pins.
	MIR::TTemporaryArray<MIR::FAttributeAssignment> Assignments{ Entries.Num() };
	int32 NumAssignments = 0;

	for (const FMaterialExpressionAggregateEntry& Entry : Entries)
	{
		// If value is present, push this attribute assignment.
		if (FValueRef AttributeValue = Em.TryInput(&Entry.Input))
		{
			Assignments[NumAssignments++] = { Aggregate->Attributes[Entry.AttributeIndex].Name, AttributeValue };
		}
	}

	// Make the aggregate value using the optional prototype and assignments.
	Prototype = Em.Aggregate(MIRAggregate, Prototype, Assignments.Left(NumAssignments));

	// Output the aggregate value
	Em.Output(0, Prototype);

	// And output each individual aggregate attribute through the invidual output pins
	for (int i = 0; i < Entries.Num(); ++i)
	{
		Em.Output(i + 1, Em.Subscript(Prototype, Entries[i].AttributeIndex));
	}
}

#endif // WITH_EDITOR
