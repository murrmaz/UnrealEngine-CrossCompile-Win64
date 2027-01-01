// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialLayerPaletteUtils.h"

#if WITH_EDITOR

#include "Containers/UnrealString.h"
#include "HAL/IConsoleManager.h"
#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "Hash/xxhash.h"
#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/IMaterialCompileHost.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialCachedDataAnalysis.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialFunctionMaterialLayerBlendInstance.h"
#include "Materials/MaterialFunctionMaterialLayerInstance.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceBuildData.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameters.h"
#include "RenderCooker/TextureBuildData.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "StaticParameterSet.h"
#include "Textures/TextureSamplerType.h"
#include "VT/RuntimeVirtualTexture.h"

#define LOCTEXT_NAMESPACE "MaterialLayerPalette"

namespace UE::MaterialLayers::PaletteUtilsPrivate
{
	/** What a guid made by MakeHashGuid holds. */
	enum class EPaletteIdTag : uint32
	{
		/** The hash of the overrides along the instance chain of an entry that change its code. Ends the ids of the entry. */
		EntryStaticOverrides = 0,
		/** The number of layers and of blends. */
		EntryCounts = 1,
	};

	/** Packs a 64 bit hash into a guid for FMaterialShaderMapId::ReferencedFunctions, tagged so that it never equals a state id. */
	static FGuid MakeHashGuid(const uint64 InHash, const EPaletteIdTag InTag)
	{
		return FGuid(static_cast<uint32>(InHash >> 32), static_cast<uint32>(InHash), 0x444C4B30u /* DLK0 */, static_cast<uint32>(InTag));
	}

	static void HashStaticParameterInfo(FXxHash64Builder& InOutHasher, FMaterialParameterInfo const& InInfo)
	{
		// Names compare without case, and the casing of a name depends on what the process registered first.
		const FString Name = InInfo.Name.ToString().ToLower();
		const int32 NameLength = Name.Len();
		const int32 Association = static_cast<int32>(InInfo.Association);
		const int32 Index = InInfo.Index;
		InOutHasher.Update(&NameLength, sizeof(NameLength));
		InOutHasher.Update(*Name, NameLength * sizeof(TCHAR));
		InOutHasher.Update(&Association, sizeof(Association));
		InOutHasher.Update(&Index, sizeof(Index));
	}

	static void HashObjectPath(FXxHash64Builder& InOutHasher, UObject const* InObject)
	{
		const FString Path = GetPathNameSafe(InObject);
		const int32 PathLength = Path.Len();
		InOutHasher.Update(&PathLength, sizeof(PathLength));
		InOutHasher.Update(*Path, PathLength * sizeof(TCHAR));
	}

	/**
	 * Hashes what translation reads from InTexture, a texture an override binds: its compile relevant state, which is the
	 * type of the texture in the code and its sampler type, its address modes, which a sampler taking them from the asset
	 * applies to LWC coordinates, whether it is a UDIM, which forces wrap, whether it is virtual textured, whether its
	 * format is HDR, which keeps its reads full precision, and the aspect ratio of its source, which a virtual texture
	 * sample reads. Not the texture itself, binding another texture with the same properties keeps the code.
	 */
	static void HashTextureCodeProperties(FXxHash64Builder& InOutHasher, UTexture const* InTexture)
	{
		uint8 Properties[5] = {};
		uint64 CompileState = 0;
		float AspectRatio = 1.0f;
		if (InTexture)
		{
			CompileState = UE::Textures::GetTextureCompileRelevantStateHash(InTexture);
			Properties[0] = 1;
			Properties[1] = static_cast<uint8>(InTexture->GetTextureAddressX());
			Properties[2] = static_cast<uint8>(InTexture->GetTextureAddressY());
			Properties[3] = static_cast<uint8>(InTexture->GetTextureAddressZ());
			Properties[4] = (InTexture->IsUDIM() ? 1 : 0) | (InTexture->VirtualTextureStreaming ? 2 : 0) | (InTexture->IsHDRFormat() ? 4 : 0);
			FTextureSource const& Source = InTexture->GetPartial<FTextureBuildData>().Source;
			const int32 SizeX = Source.GetSizeX();
			const int32 SizeY = Source.GetSizeY();
			if (SizeX > 0 && SizeY > 0)
			{
				AspectRatio = static_cast<float>(SizeX) / static_cast<float>(SizeY);
			}
		}
		InOutHasher.Update(Properties, sizeof(Properties));
		InOutHasher.Update(&CompileState, sizeof(CompileState));
		InOutHasher.Update(&AspectRatio, sizeof(AspectRatio));
	}

	/** Hashes what translation reads from InTexture, a sparse volume texture an override binds: its address modes. */
	static void HashSparseVolumeTextureCodeProperties(FXxHash64Builder& InOutHasher, USparseVolumeTexture const* InTexture)
	{
		uint8 Properties[4] = {};
		if (InTexture)
		{
			Properties[0] = 1;
			Properties[1] = static_cast<uint8>(InTexture->GetTextureAddressX());
			Properties[2] = static_cast<uint8>(InTexture->GetTextureAddressY());
			Properties[3] = static_cast<uint8>(InTexture->GetTextureAddressZ());
		}
		InOutHasher.Update(Properties, sizeof(Properties));
	}

	/** Hashes what translation reads from InTexture, a runtime virtual texture an override binds: whether its page table is adaptive. */
	static void HashRuntimeVirtualTextureCodeProperties(FXxHash64Builder& InOutHasher, URuntimeVirtualTexture const* InTexture)
	{
		const uint8 Properties[2] = { static_cast<uint8>(InTexture ? 1 : 0), static_cast<uint8>(InTexture && InTexture->GetAdaptivePageTable() ? 1 : 0) };
		InOutHasher.Update(Properties, sizeof(Properties));
	}

	/**
	 * Hashes the overrides along the instance chain of InEntry that change the code of its case, child first: the static
	 * switch and component mask overrides, the parameter collection and texture collection an override binds, and the
	 * properties of the texture, sparse volume texture and runtime virtual texture a texture override binds. The code reads
	 * a parameter collection by its index among the collections of the material, a virtual texture collection differently
	 * from a regular one, and a texture as its properties tell, see HashTextureCodeProperties.
	 */
	static uint64 HashInstanceChainCodeOverrides(UMaterialFunctionInterface const* InEntry)
	{
		FXxHash64Builder Hasher;
		// The walk is bounded, a corrupt parent chain can loop.
		TArray<UMaterialFunctionInstance const*, TInlineAllocator<8>> Visited;
		for (UMaterialFunctionInstance const* Instance = Cast<UMaterialFunctionInstance>(InEntry); Instance && !Visited.Contains(Instance); Instance = Cast<UMaterialFunctionInstance>(Instance->Parent))
		{
			Visited.Add(Instance);
			const int32 Level = Visited.Num();
			Hasher.Update(&Level, sizeof(Level));
			for (FStaticSwitchParameter const& Switch : Instance->StaticSwitchParameterValues)
			{
				if (!Switch.bOverride)
				{
					continue;
				}
				HashStaticParameterInfo(Hasher, Switch.ParameterInfo);
				const uint8 Value = Switch.Value ? 1 : 0;
				Hasher.Update(&Value, sizeof(Value));
			}
			const uint8 MaskSeparator = 0xFF;
			Hasher.Update(&MaskSeparator, sizeof(MaskSeparator));
			for (FStaticComponentMaskParameter const& Mask : Instance->StaticComponentMaskParameterValues)
			{
				if (!Mask.bOverride)
				{
					continue;
				}
				HashStaticParameterInfo(Hasher, Mask.ParameterInfo);
				const uint8 Value = (Mask.R ? 1 : 0) | (Mask.G ? 2 : 0) | (Mask.B ? 4 : 0) | (Mask.A ? 8 : 0);
				Hasher.Update(&Value, sizeof(Value));
			}
			const uint8 CollectionSeparator = 0xFE;
			Hasher.Update(&CollectionSeparator, sizeof(CollectionSeparator));
			for (FParameterCollectionParameterValue const& Value : Instance->ParameterCollectionParameterValues)
			{
				HashStaticParameterInfo(Hasher, Value.ParameterInfo);
				HashObjectPath(Hasher, Value.ParameterValue);
			}
			const uint8 TextureCollectionSeparator = 0xFD;
			Hasher.Update(&TextureCollectionSeparator, sizeof(TextureCollectionSeparator));
			for (FTextureCollectionParameterValue const& Value : Instance->TextureCollectionParameterValues)
			{
				HashStaticParameterInfo(Hasher, Value.ParameterInfo);
				HashObjectPath(Hasher, Value.ParameterValue);
				const uint8 bIsVirtual = Value.ParameterValue && Value.ParameterValue->IsVirtualCollection() ? 1 : 0;
				Hasher.Update(&bIsVirtual, sizeof(bIsVirtual));
			}
			const uint8 TextureSeparator = 0xFC;
			Hasher.Update(&TextureSeparator, sizeof(TextureSeparator));
			for (FTextureParameterValue const& Value : Instance->TextureParameterValues)
			{
				HashStaticParameterInfo(Hasher, Value.ParameterInfo);
				HashTextureCodeProperties(Hasher, Value.ParameterValue);
			}
			const uint8 SparseVolumeTextureSeparator = 0xFB;
			Hasher.Update(&SparseVolumeTextureSeparator, sizeof(SparseVolumeTextureSeparator));
			for (FSparseVolumeTextureParameterValue const& Value : Instance->SparseVolumeTextureParameterValues)
			{
				HashStaticParameterInfo(Hasher, Value.ParameterInfo);
				HashSparseVolumeTextureCodeProperties(Hasher, Value.ParameterValue);
			}
			const uint8 RuntimeVirtualTextureSeparator = 0xFA;
			Hasher.Update(&RuntimeVirtualTextureSeparator, sizeof(RuntimeVirtualTextureSeparator));
			for (FRuntimeVirtualTextureParameterValue const& Value : Instance->RuntimeVirtualTextureParameterValues)
			{
				HashStaticParameterInfo(Hasher, Value.ParameterInfo);
				HashRuntimeVirtualTextureCodeProperties(Hasher, Value.ParameterValue);
			}
		}
		return Hasher.Finalize().Hash;
	}

	static void AppendEntryIds(UMaterialFunctionInterface const* InEntry, TArray<FGuid>& InOutIds)
	{
		UMaterialFunction const* BaseFunction = InEntry ? InEntry->GetBaseFunction() : nullptr;
		if (!BaseFunction)
		{
			InOutIds.Add(FGuid());
			return;
		}

		// The code of a case is its base function, the functions that one calls and the overrides along the instance chain
		// that change it. The state ids of the entry and of its parent instances change on value edits, which do not change the code.
		InOutIds.Add(BaseFunction->StateId);

		// Sorted, the order functions are visited in says nothing about the code.
		TArray<FGuid, TInlineAllocator<16>> DependencyIds;
		BaseFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions([&DependencyIds](UMaterialFunctionInterface* InDependency)
		{
			if (InDependency)
			{
				DependencyIds.AddUnique(InDependency->StateId);
			}
			return true;
		});
		DependencyIds.Sort();
		InOutIds.Append(DependencyIds);

		InOutIds.Add(MakeHashGuid(HashInstanceChainCodeOverrides(InEntry), EPaletteIdTag::EntryStaticOverrides));
	}

	/** Returns InEntry as a function instance of the class its list holds, or null. */
	static UMaterialFunctionInstance const* CastEntry(UMaterialFunctionInterface const* InEntry, const bool bInIsBlend)
	{
		if (bInIsBlend)
		{
			return Cast<UMaterialFunctionMaterialLayerBlendInstance>(InEntry);
		}
		return Cast<UMaterialFunctionMaterialLayerInstance>(InEntry);
	}

	static void ValidateEntries(TArray<TObjectPtr<UMaterialFunctionInterface>> const& InEntries, const bool bInIsBlend, TArray<FText>& OutErrors)
	{
		const FText Kind = bInIsBlend ? LOCTEXT("BlendKind", "Blend") : LOCTEXT("LayerKind", "Layer");
		for (int32 Index = 0; Index < InEntries.Num(); ++Index)
		{
			UMaterialFunctionInterface const* EntryInterface = InEntries[Index];
			if (!EntryInterface)
			{
				OutErrors.Add(FText::Format(LOCTEXT("NullEntry", "{0} {1} is empty."), Kind, Index));
				continue;
			}

			const FText EntryName = FText::FromString(EntryInterface->GetPathName());

			// A duplicate compiles the same case twice.
			const int32 FirstIndex = InEntries.IndexOfByKey(InEntries[Index]);
			if (FirstIndex != Index)
			{
				OutErrors.Add(FText::Format(LOCTEXT("EntryDuplicate", "{0} {1} ({2}) is a duplicate of {0} {3}. Each entry can be listed only once."), Kind, Index, EntryName, FirstIndex));
			}

			UMaterialFunctionInstance const* Entry = CastEntry(EntryInterface, bInIsBlend);
			if (!Entry)
			{
				OutErrors.Add(FText::Format(LOCTEXT("EntryWrongClass", "{0} {1} ({2}) is not a material {3} instance."), Kind, Index, EntryName,
					bInIsBlend ? LOCTEXT("BlendClassName", "layer blend") : LOCTEXT("LayerClassName", "layer")));
				continue;
			}

			if (!Entry->bFinal)
			{
				OutErrors.Add(FText::Format(LOCTEXT("EntryNotFinal", "{0} {1} ({2}) is not final."), Kind, Index, EntryName));
			}
		}
	}

	/**
	 * Adds every parameter collection that a function instance in the tree of InFunction overrides to. The cached data
	 * builder resolves overrides against the palette entry only, so an override set by a nested function instance would
	 * be missed. Taking all of them can add a collection that an outer override shadows, which only costs an extra
	 * shader map id entry.
	 */
	static void AddFunctionInstanceCollectionOverrides(FMaterialCachedExpressionData& OutCachedData, UMaterialFunctionInterface* InFunction)
	{
		if (!InFunction)
		{
			return;
		}

		auto AddOverrides = [&OutCachedData](UMaterialFunctionInterface* InTreeFunction) -> bool
		{
			UMaterialFunctionInstance const* Instance = Cast<UMaterialFunctionInstance>(InTreeFunction);
			if (!Instance)
			{
				return true;
			}
			for (FParameterCollectionParameterValue const& Value : Instance->ParameterCollectionParameterValues)
			{
				if (UMaterialParameterCollection* Collection = Value.ParameterValue)
				{
					FMaterialParameterCollectionInfo NewInfo;
					NewInfo.ParameterCollection = Collection;
					NewInfo.StateId = Collection->StateId;
					OutCachedData.ParameterCollectionInfos.AddUnique(NewInfo);
				}
			}
			return true;
		};
		InFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(AddOverrides);
		AddOverrides(InFunction);
	}
}

void UE::MaterialLayers::AppendPaletteIds(FMaterialLayerPalette const& InPalette, TArray<FGuid>& InOutIds)
{
	using namespace UE::MaterialLayers::PaletteUtilsPrivate;

	// The counts tell where the layers end and the blends start.
	const uint64 EntryCounts = (static_cast<uint64>(InPalette.Layers.Num()) << 32) | static_cast<uint64>(static_cast<uint32>(InPalette.Blends.Num()));
	InOutIds.Add(MakeHashGuid(EntryCounts, EPaletteIdTag::EntryCounts));

	// Ids are appended in palette order and never deduplicated, the index of an entry is the index of its case.
	for (TObjectPtr<UMaterialFunctionInterface> const& Layer : InPalette.Layers)
	{
		AppendEntryIds(Layer, InOutIds);
	}
	for (TObjectPtr<UMaterialFunctionInterface> const& Blend : InPalette.Blends)
	{
		AppendEntryIds(Blend, InOutIds);
	}
}

bool UE::MaterialLayers::ValidatePalette(UMaterialInstance const& InInstance, FMaterialLayerPalette const& InPalette, TArray<FText>& OutErrors)
{
	const int32 NumErrorsBefore = OutErrors.Num();
	const FText InstanceName = FText::FromString(InInstance.GetPathName());

	if (!InInstance.bFinal)
	{
		OutErrors.Add(FText::Format(LOCTEXT("PaletteNotFinal", "{0} is not final, only a final material instance can declare a material layer palette."), InstanceName));
	}

	if (!InInstance.GetPartial<FMaterialInstanceBuildData>().IsStaticPermutationAllowedForCandidateParent(InInstance.Parent))
	{
		OutErrors.Add(FText::Format(LOCTEXT("PermutationsDisallowed", "{0}: its parent {1} does not allow static permutations, which a material layer palette is."),
			InstanceName, FText::FromString(GetPathNameSafe(InInstance.Parent))));
	}

	PaletteUtilsPrivate::ValidateEntries(InPalette.Layers, false, OutErrors);
	PaletteUtilsPrivate::ValidateEntries(InPalette.Blends, true, OutErrors);

	return OutErrors.Num() == NumErrorsBefore;
}

bool UE::MaterialLayers::SetMaterialLayerPalette(UMaterialInstance& InOutInstance, FMaterialLayerPalette const& InPalette, TArray<FText>& OutErrors)
{
	// Removing a palette is always allowed, also from an instance that is no longer final.
	if (!InPalette.IsEmpty() && !ValidatePalette(InOutInstance, InPalette, OutErrors))
	{
		return false;
	}

	FStaticParameterSet NewParameters = InOutInstance.GetStaticParameters();
	NewParameters.MaterialLayerPalette = InPalette;

	SortPaletteEntries(NewParameters.MaterialLayerPalette);

	InOutInstance.UpdateStaticPermutation(NewParameters);
	return true;
}

void UE::MaterialLayers::AppendPaletteToShaderMapId(FMaterialLayerPalette const& InPalette, FMaterialShaderMapId& InOutId)
{
	using namespace UE::MaterialLayers::PaletteUtilsPrivate;

	AppendPaletteIds(InPalette, InOutId.ReferencedFunctions);

	// The entries are not part of the cached expression data of the material, so what they reference is gathered here.
	FMaterialCachedExpressionData PaletteData;
	UE::MaterialBuild::AnalyzeFunctionReferences(PaletteData, InPalette.Layers);
	UE::MaterialBuild::AnalyzeFunctionReferences(PaletteData, InPalette.Blends);
	for (TObjectPtr<UMaterialFunctionInterface> const& Entry : InPalette.Layers)
	{
		AddFunctionInstanceCollectionOverrides(PaletteData, Entry.Get());
	}
	for (TObjectPtr<UMaterialFunctionInterface> const& Entry : InPalette.Blends)
	{
		AddFunctionInstanceCollectionOverrides(PaletteData, Entry.Get());
	}

	for (FMaterialParameterCollectionInfo const& CollectionInfo : PaletteData.ParameterCollectionInfos)
	{
		InOutId.ReferencedParameterCollections.AddUnique(CollectionInfo.StateId);
	}
	if (PaletteData.EditorOnlyData && !PaletteData.EditorOnlyData->ReferencedExternalCodeExpressionClasses.IsEmpty())
	{
		const uint64 PaletteHash = UE::Materials::GetMaterialCompileHost().GetExternalCodeReferencesHash(PaletteData);
		FXxHash64Builder Hasher;
		Hasher.Update(&InOutId.ExternalCodeReferencesHash, sizeof(InOutId.ExternalCodeReferencesHash));
		Hasher.Update(&PaletteHash, sizeof(PaletteHash));
		InOutId.ExternalCodeReferencesHash = Hasher.Finalize().Hash;
	}

	// As for the functions a material calls, see FMaterialBuildData::GetForceRecompileTextureIdsHash: the compile relevant
	// state of the textures the expressions of the entries and of the functions they call reference.
	IConsoleVariable const* const TextureStateInShaderMapHash = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.TextureStateInShaderMapHash"));
	if (!TextureStateInShaderMapHash || TextureStateInShaderMapHash->GetBool())
	{
		uint64 TexturesHash = 0;
		for (FMaterialFunctionInfo const& FunctionInfo : PaletteData.FunctionInfos)
		{
			if (!FunctionInfo.Function)
			{
				continue;
			}
			for (TObjectPtr<UMaterialExpression> const& Expression : FunctionInfo.Function->GetExpressions())
			{
				if (Expression)
				{
					TexturesHash += Expression->GetTexturesForceMaterialRecompileHash();
				}
			}
		}
		InOutId.TextureReferencesHash += TexturesHash;
	}
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
