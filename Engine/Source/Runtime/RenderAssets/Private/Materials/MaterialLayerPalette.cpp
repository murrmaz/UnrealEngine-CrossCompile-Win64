// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialLayerPalette.h"

#include "Algo/StableSort.h"
#include "Containers/UnrealString.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Templates/TypeHash.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialLayerPalette)

bool FMaterialLayerPalette::operator==(FMaterialLayerPalette const& InOther) const
{
	return Layers == InOther.Layers && Blends == InOther.Blends;
}

uint32 GetTypeHash(FMaterialLayerPalette const& InPalette)
{
	uint32 Hash = GetTypeHash(InPalette.Layers.Num());
	for (TObjectPtr<UMaterialFunctionInterface> const& Layer : InPalette.Layers)
	{
		Hash = HashCombineFast(Hash, GetTypeHash(Layer));
	}
	Hash = HashCombineFast(Hash, GetTypeHash(InPalette.Blends.Num()));
	for (TObjectPtr<UMaterialFunctionInterface> const& Blend : InPalette.Blends)
	{
		Hash = HashCombineFast(Hash, GetTypeHash(Blend));
	}
	return Hash;
}

namespace UE::MaterialLayers::PalettePrivate
{
	static void SortEntries(TArray<TObjectPtr<UMaterialFunctionInterface>>& InOutEntries)
	{
		// Object names compare without case, so paths are unique ignoring case and two equal keys are the same object or both
		// null. Ignoring case keeps the order the same whichever casing a process first registered a name with.
		Algo::StableSortBy(InOutEntries, [](TObjectPtr<UMaterialFunctionInterface> const& InEntry)
		{
			return InEntry ? InEntry->GetPathName() : FString();
		}, [](FString const& InA, FString const& InB)
		{
			if (InA.IsEmpty() || InB.IsEmpty())
			{
				return !InA.IsEmpty() && InB.IsEmpty();
			}
			return InA.Compare(InB, ESearchCase::IgnoreCase) < 0;
		});
	}
}

void FMaterialLayerPalette::ConditionalPostLoadEntries() const
{
	for (TArray<TObjectPtr<UMaterialFunctionInterface>> const* const Entries : { &Layers, &Blends })
	{
		for (UMaterialFunctionInterface* Entry : *Entries)
		{
			if (Entry)
			{
				Entry->ConditionalPostLoad();
			}
		}
	}
}

#if WITH_EDITORONLY_DATA
bool FMaterialLayerPalette::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> InPredicate) const
{
	for (TArray<TObjectPtr<UMaterialFunctionInterface>> const* const Entries : { &Layers, &Blends })
	{
		for (UMaterialFunctionInterface* Entry : *Entries)
		{
			if (!Entry)
			{
				continue;
			}
			if (!Entry->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(InPredicate))
			{
				return false;
			}
			if (!InPredicate(Entry))
			{
				return false;
			}
		}
	}
	return true;
}
#endif // WITH_EDITORONLY_DATA

void UE::MaterialLayers::SortPaletteEntries(FMaterialLayerPalette& InOutPalette)
{
	PalettePrivate::SortEntries(InOutPalette.Layers);
	PalettePrivate::SortEntries(InOutPalette.Blends);
}
