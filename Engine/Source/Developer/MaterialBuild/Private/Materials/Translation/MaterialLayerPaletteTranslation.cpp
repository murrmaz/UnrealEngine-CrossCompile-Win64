// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialLayerTranslationPrivate.h"

#if WITH_EDITOR

#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialLayerPalette.h"
#include "Materials/MaterialLayerSignature.h"
#include "Materials/MaterialLayerSlotTable.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialFrontend.h"
#include "Materials/Translation/MaterialGraph.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialTranslator_MIR.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "StaticParameterSet.h"

namespace MaterialTranslation
{

// Returns whether every entry of InEntries is a final material function instance, reporting the first that is not.
// Null entries are left to BuildPaletteEntries.
static bool CheckPaletteEntriesAreFinal(FMaterialFrontend& InOutFrontend, TConstArrayView<TObjectPtr<UMaterialFunctionInterface>> InEntries, const bool bInBlends)
{
	TCHAR const* const KindName = bInBlends ? TEXT("blend") : TEXT("layer");
	for (int32 EntryIndex = 0; EntryIndex < InEntries.Num(); ++EntryIndex)
	{
		UMaterialFunctionInterface const* const Entry = InEntries[EntryIndex];
		if (!Entry)
		{
			continue;
		}

		if (!Entry->IsFinal())
		{
			InOutFrontend.AddError(nullptr, FString::Printf(TEXT("Material layer palette %s %d ('%s') is not a final material function instance."), KindName, EntryIndex, *Entry->GetName()));
			return false;
		}
	}
	return true;
}

// Builds the entries InEntries of the palette as material layers named "Layer<index>" or "Blend<index>", and adds them
// to InOutBodies with the function of each in InOutFunctions. Returns whether all of them were built.
static bool BuildPaletteEntries(
	FMaterialEmitter& InOutEm,
	FMaterialFrontend& InOutFrontend,
	TConstArrayView<TObjectPtr<UMaterialFunctionInterface>> InEntries,
	const bool bInBlends,
	UE::MaterialLayers::FLayerSignature const& InSignature,
	TIndirectArray<Private::FMaterialLayerBody>& InOutBodies,
	TArray<UMaterialFunctionInterface*>& InOutFunctions)
{
	TCHAR const* const KindName = bInBlends ? TEXT("blend") : TEXT("layer");
	for (int32 EntryIndex = 0; EntryIndex < InEntries.Num(); ++EntryIndex)
	{
		UMaterialFunctionInterface* const Entry = InEntries[EntryIndex];
		if (!Entry)
		{
			InOutFrontend.AddError(nullptr, FString::Printf(TEXT("The material layer palette has no function for %s %d."), KindName, EntryIndex));
			return false;
		}

		FText SignatureError;
		if (!UE::MaterialLayers::MatchesSignature(Entry, InSignature, bInBlends, SignatureError))
		{
			InOutFrontend.AddError(nullptr, FString::Printf(TEXT("Material layer palette %s %d ('%s') cannot be used by the Dynamic Layers expression of the material: %s"), KindName, EntryIndex, *Entry->GetName(), *SignatureError.ToString()));
			return false;
		}

		Private::FMaterialLayerBody* const Body = new Private::FMaterialLayerBody();
		InOutBodies.Add(Body);
		InOutFunctions.Add(Entry);

		const FString Name = FString::Printf(TEXT("%s%d"), bInBlends ? TEXT("Blend") : TEXT("Layer"), EntryIndex);
		if (!Private::BuildMaterialLayerBody(InOutEm, *Entry, Name, *Body))
		{
			InOutFrontend.AddError(nullptr, FString::Printf(TEXT("Material layer palette %s %d ('%s') failed to translate."), KindName, EntryIndex, *Entry->GetName()));
			return false;
		}

		// A poison value carries its own error, which nothing would read and report from a layer no slot is known to
		// select.
		if (!Body->Function)
		{
			InOutFrontend.AddError(nullptr, FString::Printf(TEXT("Material layer palette %s %d ('%s') produces no valid payload value."), KindName, EntryIndex, *Entry->GetName()));
			return false;
		}

		if (Body->bIsBlend != bInBlends)
		{
			InOutFrontend.AddError(nullptr, FString::Printf(TEXT("Material layer palette %s %d ('%s') is not a %s function."), KindName, EntryIndex, *Entry->GetName(), KindName));
			return false;
		}
	}
	return true;
}

bool Private::EnsureMaterialLayerPaletteBuilt(FMaterialEmitter& InOutEm, UE::MaterialLayers::FLayerSignature const& InSignature)
{
	FMaterialGraph* const Graph = InOutEm.GetGraph();
	check(Graph && Graph->Frontend);
	FMaterialFrontend& Frontend = *Graph->Frontend;

	Private::FMaterialLayerPaletteBuild& Build = InOutEm.BuildUserData().GetOrSetNew<Private::FMaterialLayerPaletteBuild>();
	if (Build.bAttemptedBuild)
	{
		return !Frontend.HasErrors();
	}
	Build.bAttemptedBuild = true;

	FStaticParameterSet const* const StaticParameters = InOutEm.GetStaticParameterSet();
	if (!StaticParameters || StaticParameters->MaterialLayerPalette.IsEmpty())
	{
		return true;
	}

	FMaterialLayerPalette const& Palette = StaticParameters->MaterialLayerPalette;

	// The static parameters along the instance chain of an entry are what identifies its code, and only a final entry
	// guarantees no descendant changes them. Checked here because a palette can be set by paths that do not validate it.
	if (!CheckPaletteEntriesAreFinal(Frontend, Palette.Layers, false)
		|| !CheckPaletteEntriesAreFinal(Frontend, Palette.Blends, true))
	{
		return false;
	}

	// Where the platform cannot run a palette, the Dynamic Layers expression outputs its input.
	FMaterialModuleParams const& ModuleParams = InOutEm.GetModuleParams();
	if (!ModuleParams.bForceMaterialLayerDispatch && !SupportsMaterialLayerDispatch(ModuleParams.ShaderPlatform))
	{
		return true;
	}

	// A word of the slot table has room for that many cases.
	if (Palette.Layers.Num() > UE::MaterialLayers::MaxPaletteCases || Palette.Blends.Num() > UE::MaterialLayers::MaxPaletteCases)
	{
		Frontend.AddError(nullptr, FString::Printf(TEXT("The material layer palette has %d layers and %d blends, it can hold at most %d of each."), Palette.Layers.Num(), Palette.Blends.Num(), UE::MaterialLayers::MaxPaletteCases));
		return false;
	}

	// Each layer and blend is the body of a graph function, which takes an entry point of the module, and the module
	// analysis supports at most MIR::MaxEntryPoints. Entry points the material adds later are still caught by the analysis.
	const int32 NumFreeEntryPoints = MIR::MaxEntryPoints - InOutEm.GetModule().GetNumEntryPoints();
	if (Palette.Layers.Num() + Palette.Blends.Num() > NumFreeEntryPoints)
	{
		Frontend.AddError(nullptr, FString::Printf(TEXT("The material layer palette has %d layers and %d blends, the material has room for at most %d of them in total."), Palette.Layers.Num(), Palette.Blends.Num(), FMath::Max(NumFreeEntryPoints, 0)));
		return false;
	}

	if (!BuildPaletteEntries(InOutEm, Frontend, Palette.Layers, false, InSignature, Build.Layers, Build.LayerFunctions)
		|| !BuildPaletteEntries(InOutEm, Frontend, Palette.Blends, true, InSignature, Build.Blends, Build.BlendFunctions))
	{
		return false;
	}

	Build.bBodiesBuilt = true;
	return true;
}

bool Private::CheckMaterialLayerPaletteBuilt(Private::FTranslation& InOutT)
{
	FStaticParameterSet const* const StaticParameters = InOutT.Params.StaticParameters;
	if (!StaticParameters || StaticParameters->MaterialLayerPalette.IsEmpty())
	{
		return true;
	}

	if (InOutT.Frontend.HasErrors())
	{
		return false;
	}

	Private::FMaterialLayerPaletteBuild const* const Build = InOutT.BuildUserData.Get<Private::FMaterialLayerPaletteBuild>();
	if (!Build || !Build->Expression)
	{
		InOutT.Frontend.AddError(nullptr, TEXT("The material has a material layer palette, it must have exactly one Dynamic Layers expression."));
		return false;
	}

	return true;
}

// Reports every read the layers and blends of the palette make that a layer cannot make.
static void CheckMaterialLayerPaletteReads(Private::FTranslation& InOutT)
{
	Private::FMaterialLayerPaletteBuild const* const Palette = InOutT.BuildUserData.Get<Private::FMaterialLayerPaletteBuild>();
	if (!Palette || !Palette->bBodiesBuilt)
	{
		return;
	}

	for (TIndirectArray<Private::FMaterialLayerBody> const* const Bodies : { &Palette->Layers, &Palette->Blends })
	{
		for (Private::FMaterialLayerBody const& Body : *Bodies)
		{
			Private::CheckMaterialLayerBodyReads(InOutT, Body);
		}
	}
}

// Checks that each layer and blend of the palette got the uniform table it gets when translated on its own
// (TranslateMaterialLayer), which is what its layer buffers are filled from, and reports an error for each one that did
// not. Needs the uniforms of the module registered.
static void CheckMaterialLayerPaletteLayouts(Private::FTranslation& InOutT)
{
	Private::FMaterialLayerPaletteBuild const* const Palette = InOutT.BuildUserData.Get<Private::FMaterialLayerPaletteBuild>();

	// TranslateMaterialLayer checks that it runs on the game thread, as the update of the layer functions of a material does.
	if (!Palette || !Palette->bBodiesBuilt)
	{
		return;
	}

	const auto CheckBodies = [&InOutT](TIndirectArray<Private::FMaterialLayerBody> const& InBodies, TConstArrayView<UMaterialFunctionInterface*> InFunctions, TCHAR const* InKindName)
	{
		for (int32 EntryIndex = 0; EntryIndex < InBodies.Num(); ++EntryIndex)
		{
			Private::FMaterialLayerBody const& Body = InBodies[EntryIndex];
			if (!Body.Function || !Body.TableData)
			{
				continue;
			}

			// The analysis allocates no uniform for a body nothing calls, as when the Dynamic Layers expression is not
			// connected to an output, and the material has no code for it to mismatch.
			if (!InOutT.Module->IsEntryPointAnalyzed(static_cast<MIR::FFunctionGraph const*>(Body.Function)->EntryPointIndex))
			{
				continue;
			}

			TArray<FString> Errors;
			const FTranslateMaterialLayerParams Params{
				.LayerRoot = InFunctions[EntryIndex],
				.ShaderPlatform = InOutT.Params.ShaderPlatform,
				.TargetPlatform = InOutT.Params.TargetPlatform,
				.QualityLevel = InOutT.Params.QualityLevel,
				.OutCompileErrors = &Errors,
			};
			FMaterialLayerTranslation Standalone;
			if (!TranslateMaterialLayer(Params, Standalone))
			{
				InOutT.Frontend.AddError(nullptr, FString::Printf(TEXT("Material layer palette %s %d ('%s') does not translate on its own: %s"), InKindName, EntryIndex, *InFunctions[EntryIndex]->GetName(), *FString::Join(Errors, TEXT(" | "))));
				continue;
			}

			if (!Private::HaveSameMaterialLayerUniformLayout(Body.TableData->GetUniformTable(), Standalone.UniformLayout.UniformTable))
			{
				InOutT.Frontend.AddError(nullptr, FString::Printf(TEXT("Material layer palette %s %d ('%s') reads its uniforms differently in this material than on its own, so its layer buffers would not match the code of the material."), InKindName, EntryIndex, *InFunctions[EntryIndex]->GetName()));
			}
		}
	};

	CheckBodies(Palette->Layers, Palette->LayerFunctions, TEXT("layer"));
	CheckBodies(Palette->Blends, Palette->BlendFunctions, TEXT("blend"));
}

void Private::CheckMaterialLayerPalette(Private::FTranslation& InOutT, const bool bInAnalyzed)
{
	// Checked whether the analysis succeeded or not, so a read a layer cannot make is what gets reported.
	CheckMaterialLayerPaletteReads(InOutT);
	if (bInAnalyzed && !InOutT.Frontend.HasErrors())
	{
		CheckMaterialLayerPaletteLayouts(InOutT);
	}
}


bool RegisterDynamicLayersExpression(FMaterialEmitter& InOutEm, UMaterialExpression const& InExpression)
{
	Private::FMaterialLayerPaletteBuild& Build = InOutEm.BuildUserData().GetOrSetNew<Private::FMaterialLayerPaletteBuild>();
	if (Build.Expression && Build.Expression != &InExpression)
	{
		return false;
	}
	Build.Expression = &InExpression;
	return true;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
