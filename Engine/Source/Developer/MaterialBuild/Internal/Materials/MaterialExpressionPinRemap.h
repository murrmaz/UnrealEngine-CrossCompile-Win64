// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Algo/Count.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "MaterialShared.h"
#include "Materials/MaterialExpression.h"

#if WITH_EDITOR

#define UE_API MATERIALBUILD_API

/** Keeps the pins and connections of expressions whose pins follow an attribute list when the list is edited. */
namespace UE::MaterialBuild
{
	/**
	 * Matches the pins of a node built from an attribute list across an edit of that list, by attribute rather than by position.
	 * Pin 0 is the node's fixed pin and pin i + 1 belongs to attribute i. Pins without a match are INDEX_NONE.
	 * EditedAttributeIndex is the element changed from the details panel, or INDEX_NONE, e.g. when a script sets the whole list.
	 */
	template <typename AttributeType>
	void MatchAttributePins(const TArray<AttributeType>& Attributes, const TArray<AttributeType>& PreEditAttributes, int32 EditedAttributeIndex, TArray<int32>& OutNewToOldPin, TArray<int32>& OutOldToNewPin)
	{
		OutNewToOldPin.Init(INDEX_NONE, Attributes.Num() + 1);
		OutOldToNewPin.Init(INDEX_NONE, PreEditAttributes.Num() + 1);
		OutNewToOldPin[0] = 0;
		OutOldToNewPin[0] = 0;
		for (int32 Attribute = 0; Attribute < Attributes.Num(); ++Attribute)
		{
			for (int32 PreEditAttribute = 0; PreEditAttribute < PreEditAttributes.Num(); ++PreEditAttribute)
			{
				if (OutOldToNewPin[PreEditAttribute + 1] == INDEX_NONE && PreEditAttributes[PreEditAttribute] == Attributes[Attribute])
				{
					OutNewToOldPin[Attribute + 1] = PreEditAttribute + 1;
					OutOldToNewPin[PreEditAttribute + 1] = Attribute + 1;
					break;
				}
			}
		}

		// An attribute changed from the details panel keeps its pin and connections
		const int32 EditedPinIndex = EditedAttributeIndex + 1;
		if (Attributes.Num() == PreEditAttributes.Num() && Attributes.IsValidIndex(EditedAttributeIndex) &&
			OutNewToOldPin[EditedPinIndex] == INDEX_NONE && OutOldToNewPin[EditedPinIndex] == INDEX_NONE)
		{
			OutNewToOldPin[EditedPinIndex] = EditedPinIndex;
			OutOldToNewPin[EditedPinIndex] = EditedPinIndex;
		}
	}

	/**
	 * Removes the repeated attributes an edit added, keeping the first ones. Older versions allowed repeats, so an attribute
	 * can stay listed as many times as it was before the edit.
	 */
	template <typename AttributeType>
	void RemoveAddedRepeatedAttributes(UMaterialExpression* Expression, TArray<AttributeType>& Attributes, const TArray<AttributeType>& PreEditAttributes)
	{
		const int32 NumAttributes = Attributes.Num();
		TMap<AttributeType, int32> NumKept;
		for (int32 Index = 0; Index < Attributes.Num(); )
		{
			const AttributeType& Attribute = Attributes[Index];
			const int32 NumAllowed = FMath::Max(1, (int32)Algo::Count(PreEditAttributes, Attribute));
			int32& NumKeptForAttribute = NumKept.FindOrAdd(Attribute);
			if (NumKeptForAttribute == NumAllowed)
			{
				Attributes.RemoveAt(Index);
				continue;
			}
			++NumKeptForAttribute;
			++Index;
		}

		if (Attributes.Num() != NumAttributes)
		{
			UE_LOGF(LogMaterial, Warning, "%ls: removed %d repeated attributes, which can't be added.", *Expression->GetPathName(), NumAttributes - Attributes.Num());
		}
	}

	// Reorders Items to match the new pins, where item i belongs to pin i + FirstPinIndex. Items of new pins are default constructed.
	template <typename ItemType>
	void RemapPinItems(TArray<ItemType>& Items, const TArray<int32>& NewToOldPin, int32 FirstPinIndex)
	{
		TArray<ItemType> NewItems;
		NewItems.SetNum(NewToOldPin.Num() - FirstPinIndex);
		for (int32 Index = 0; Index < NewItems.Num(); ++Index)
		{
			const int32 OldPinIndex = NewToOldPin[Index + FirstPinIndex];
			if (OldPinIndex != INDEX_NONE && Items.IsValidIndex(OldPinIndex - FirstPinIndex))
			{
				NewItems[Index] = MoveTemp(Items[OldPinIndex - FirstPinIndex]);
			}
		}
		Items = MoveTemp(NewItems);
	}

	/** Moves inputs reading the outputs of Expression to the new output of the same attribute, or disconnects them if it was removed. Changed inputs are recorded for undo. */
	UE_API void RemapInputsReadingOutputs(UMaterialExpression* Expression, const TArray<int32>& OldToNewPin);
}

#undef UE_API

#endif // WITH_EDITOR
