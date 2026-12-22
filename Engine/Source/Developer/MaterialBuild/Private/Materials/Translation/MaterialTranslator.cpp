// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Drives material translation: dispatches each translation to the MIR or the legacy translator, and gates MIR
// translations behind an optional legacy compatibility pass.

#include "Materials/Translation/MaterialTranslator.h"
#include "HAL/IConsoleManager.h"

static TAutoConsoleVariable<int32> CVarEnforceLegacySupport(
	TEXT("r.Material.Translator.EnforceLegacySupport"),
	0,
	TEXT("Enforces that materials stay supported by the legacy translator.\n")
	TEXT("When enabled, the editor translates a material with the legacy translator before the material translator,\n")
	TEXT("and fails the translation with legacy's own errors if legacy rejects it.\n")
	TEXT(" 0: Disabled\n")
	TEXT(" 1: Only for data validation, material editor previews, and materials with unsaved edits\n")
	TEXT(" 2: For every editor translation\n")
	TEXT(" 3: For every editor and cook translations"),
	ECVF_Default);

#if WITH_EDITOR

#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialShaderMapKey.h"
#include "Materials/Translation/MaterialTranslatorDDC.h"
#include "Materials/Translation/MaterialTranslator_MIR.h"
#include "UObject/Package.h"

namespace MaterialTranslation
{

static TAutoConsoleVariable<float> CVarMaterialTranslationTimeDisplayThreshold(
	TEXT("r.Material.TranslationTimeDisplayThreshold"),
	1.0f,
	TEXT("Time in seconds at or above which a material translation is logged at Display verbosity. Faster translations are logged at Verbose verbosity instead. Translations that failed or were served from the DDC are not logged."));

// Whether the material, any parent in its instance chain, or any function it uses has unsaved edits.
static bool HasUnsavedEdits(UMaterialInterface const* InMaterialInterface)
{
	if (InMaterialInterface == nullptr)
	{
		return false;
	}

	for (UMaterialInterface const* Current = InMaterialInterface; Current != nullptr; )
	{
		if (Current->GetPackage()->IsDirty())
		{
			return true;
		}

		UMaterialInstance const* Instance = Cast<UMaterialInstance>(Current);
		Current = Instance != nullptr ? Instance->Parent.Get() : nullptr;
	}

	// Covers nested functions and material layer and blend functions.
	for (FMaterialFunctionInfo const& FunctionInfo : InMaterialInterface->GetCachedExpressionData().FunctionInfos)
	{
		if (FunctionInfo.Function != nullptr && FunctionInfo.Function->GetPackage()->IsDirty())
		{
			return true;
		}
	}

	return false;
}

// Whether translation should be preceded by a legacy compatibility pass.
static bool ShouldRunLegacyCompatibilityValidation(FTranslateMaterialParams const& Params)
{
	const int32 Mode = CVarEnforceLegacySupport.GetValueOnAnyThread();
	if (Mode == 0)
	{
		return false;
	}

	// Below level 3 the pass is only an authoring time guard, so cook skips it.
	if ((Params.TargetPlatform != nullptr || IsRunningCookCommandlet()) && Mode < 3)
	{
		return false;
	}

	// Node thumbnails translate one expression at a time and would multiply the pass per node.
	if (Params.PreviewExpression != nullptr)
	{
		return false;
	}

	// The stats panel retranslates a graph the editing resource already validated.
	if (Params.Material->IsUsedForMaterialStats())
	{
		return false;
	}

	// A non-default usage is a derived operation (bake, lightmass export, custom output query) on an already-authored material.
	if (Params.ShaderMapId->Usage != EMaterialShaderMapUsage::Default)
	{
		return false;
	}

	// Data validation sees saved, clean packages (save validation runs after the save, submit validation in a fresh process).
	if (Params.bForceLegacyCompatibilityValidation || Mode >= 2)
	{
		return true;
	}

	// Material and function editor previews live in the transient package so are never dirty, but they are what the artist is editing.
	if (Params.Material->IsPreview())
	{
		return true;
	}

	// Errors only need surfacing while authoring, an unedited asset was validated when it was saved.
	// Gating on unsaved edits keeps the pass out of editor startup, PostLoad, bulk recompiles and platform preview switches.
	UMaterialInterface const* MaterialInterface = Params.Material->GetMaterialInterface();
	if (MaterialInterface == nullptr)
	{
		return false;
	}

	// Package and instance chain reads are game thread only. Translations elsewhere keep the unconditional behaviour.
	if (!ensureMsgf(IsInGameThread(), TEXT("Legacy compatibility validation expects game thread translation.")))
	{
		return true;
	}

	return HasUnsavedEdits(MaterialInterface);
}

// Translates with the legacy translator purely to discover whether it accepts this material.
// Returns true when legacy succeeded.
// Note on errors: the legacy translator does not honour Params.OutCompileErrors. It writes
// FMaterial::CompileErrors and FMaterial::ErrorExpressions directly and clears both at the start of
// Translate, so on failure they have to be mirrored.
static bool RunLegacyCompatibilityValidation(FTranslateMaterialParams const& Params)
{
	// Copy the id with the flag cleared and the forced-dynamic switches restored, so the legacy DDC key matches the key a
	// real legacy translation of this resource would produce and the pass can hit entries already populated by legacy mode runs.
	FMaterialShaderMapId LegacyShaderMapId = *Params.ShaderMapId;
	LegacyShaderMapId.bUsingNewHLSLGenerator = false;
	UE::MaterialBuild::RestoreForcedDynamicStaticSwitches(LegacyShaderMapId, *Params.StaticParameters);

	// TargetInsights is nulled so the pass cannot clobber the MIR insights payload the material editor reads.
	FTranslateMaterialParams LegacyParams = Params;
	LegacyParams.ShaderMapId = &LegacyShaderMapId;
	LegacyParams.TargetInsights = nullptr;

	FMaterialCompilationOutput DiscardedOutput;
	TRefCountPtr<FSharedShaderCompilerEnvironment> DiscardedEnvironment;
	bool bDiscardedCacheHit = false;

	double const ValidationStartTime = FPlatformTime::Seconds();
	bool const bLegacyAccepted = UE::MaterialBuild::GetEngineHost().TranslateMaterialToHLSLLegacy(LegacyParams, DiscardedOutput, DiscardedEnvironment, bDiscardedCacheHit);
	double const ValidationTime = FPlatformTime::Seconds() - ValidationStartTime;

	// The sampler estimates are verbose logged to help when calibrating r.Material.Translator.MIRSamplerEstimateBias.
	UE_LOGF(LogMaterial, Verbose, "Material '%ls' legacy compatibility validation took %.3f seconds (accepted=%d, cacheHit=%d, estimatedSamplersVS=%u, estimatedSamplersPS=%u).",
		*Params.Material->GetMaterialInterface()->GetFullName(), ValidationTime, bLegacyAccepted ? 1 : 0, bDiscardedCacheHit ? 1 : 0,
		DiscardedOutput.EstimatedNumTextureSamplesVS, DiscardedOutput.EstimatedNumTextureSamplesPS);

	if (!bLegacyAccepted)
	{
		UE_LOGF(LogMaterial, Display, "Material '%ls' was rejected by the legacy translator, so its legacy errors are reported and the material translator is not run, because r.Material.Translator.EnforceLegacySupport is enabled.",
			*Params.Material->GetMaterialInterface()->GetFullName());
	}

	return bLegacyAccepted;
}

void CacheMaterialsForBulkRecompile(int32 NumOwners, int32 NumLeadingOwners, TFunctionRef<void(int32 OwnerIndex)> BeginOwner, TFunctionRef<void(int32 OwnerIndex)> FinishOwner)
{
	check(IsInGameThread());
	CacheWithMaterialTranslationPrefetch(NumOwners, NumLeadingOwners, BeginOwner, FinishOwner);
}

EMaterialTranslationResult TranslateMaterialToHLSL(const FTranslateMaterialParams& Params, FMaterialCompilationOutput& OutCompilationOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>& OutMaterialEnvironment)
{
	const bool bUseNew = Params.ShaderMapId->bUsingNewHLSLGenerator;

	// Diagnostic translation logging, gated by the same flag as the legacy translator (HLSLMaterialTranslator.cpp:1188).
	static bool const bVerbose = FParse::Param(FCommandLine::Get(), TEXT("verbosematerialtranslation"));
	if (bVerbose && bUseNew != (GetDefaultMaterialTranslatorProfile() != EMaterialTranslatorProfile::Legacy))
	{
		UE_LOGF(LogMaterial, Display, "Overriding default material translator to use %ls for '%ls'.", bUseNew ? TEXT("MIR") : TEXT("legacy"), *Params.Material->GetMaterialInterface()->GetFullName());
	}

	// Legacy compatibility gate. Runs above the MIR DDC lookup deliberately.
	if (bUseNew && ShouldRunLegacyCompatibilityValidation(Params))
	{
		if (!RunLegacyCompatibilityValidation(Params))
		{
			if (Params.OutCompileErrors && Params.OutCompileErrors != &Params.Material->GetCompileErrorsMutable())
			{
				*Params.OutCompileErrors = Params.Material->GetCompileErrors();
			}
			if (Params.OutErrorExpressions && Params.OutErrorExpressions != &Params.Material->GetErrorExpressionsMutable())
			{
				*Params.OutErrorExpressions = ObjectPtrWrap(Params.Material->GetErrorExpressions());
			}
			return EMaterialTranslationResult::Failed;
		}
	}

	// Time the whole call so both translator paths are covered by a single measurement, including any setup cost
	// paid to reach a translation.
	const double TranslateStartTime = FPlatformTime::Seconds();

	bool bWasCacheHit = false;
	EMaterialTranslationResult Result;
	if (bUseNew)
	{
		Result = Private::TranslateMaterialToHLSL_MIR(Params, OutCompilationOutput, OutMaterialEnvironment, bWasCacheHit);
	}
	else
	{
		const bool bTranslated = UE::MaterialBuild::GetEngineHost().TranslateMaterialToHLSLLegacy(Params, OutCompilationOutput, OutMaterialEnvironment, bWasCacheHit);
		Result = bTranslated ? EMaterialTranslationResult::Succeeded : EMaterialTranslationResult::Failed;
	}

	const double TranslationTime = FPlatformTime::Seconds() - TranslateStartTime;

	// Report elapsed wall time for the call whenever a translation succeeded and its results were not populated from the
	// DDC. Slow ones surface at Display so they appear without extra logging config, the rest at Verbose.
	if (Result == EMaterialTranslationResult::Succeeded && !bWasCacheHit)
	{
		if (TranslationTime >= CVarMaterialTranslationTimeDisplayThreshold.GetValueOnAnyThread())
		{
			UE_LOGF(LogMaterial, Display, "Material '%ls' %ls translation took %.3f seconds.", *Params.Material->GetMaterialInterface()->GetFullName(), bUseNew ? TEXT("MIR") : TEXT("legacy"), TranslationTime);
		}
		else
		{
			UE_LOGF(LogMaterial, Verbose, "Material '%ls' %ls translation took %.3f seconds.", *Params.Material->GetMaterialInterface()->GetFullName(), bUseNew ? TEXT("MIR") : TEXT("legacy"), TranslationTime);
		}
	}

	return Result;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
