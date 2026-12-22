// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The state of a translation to MIR and the pipeline steps that the translation of a material
// (MaterialTranslator_MIR.cpp) and the translation of a layer root (MaterialLayerTranslation.cpp) share.

#pragma once

#if WITH_EDITOR

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "MaterialExpressionIO.h"
#include "Materials/MaterialLayersFunctions.h"
#include "Materials/MaterialProperty.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialFrontend.h"
#include "Materials/Translation/MaterialGraph.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRModuleAnalyzer.h"
#include "MIR/MIRUserData.h"
#include "Misc/MemStack.h"
#include "Misc/Optional.h"
#include "Tasks/Task.h"
#include "UObject/ObjectPtr.h"

class UMaterialExpression;

namespace MaterialTranslation::Private
{

// An error of a module generation as it is presented, with the expression it comes from, if any.
struct FTranslationError
{
	UMaterialExpression* Expression = nullptr;
	FString Message;
};

// What a translation owes to objects it shares with other translations and the editor. The translation only fills it;
// PublishTranslationFeedback does the writes.
struct FTranslationFeedback
{
	// The errors of a failed module generation, in the order they are reported.
	TArray<FTranslationError> Errors;

	// The layer stack the static parameter set overrides, when the layers expression built it.
	TOptional<FMaterialLayersFunctions> InstancedLayers;
};

// Everything the translation of a material to MIR works on: the settings it is translated with, the module it generates,
// and the state the build of the module and its analysis share.
struct FTranslation
{
	FTranslation(FMaterialModuleParams&& InParams, MIR::FModule& InModule)
		: Params(MoveTemp(InParams))
		, Module(&InModule)
		, ModuleData(FMaterialModuleData::Get(InModule))
		, BuildUserData(SharedAllocator)
		, Frontend(InModule, Params.TargetInsights, ModuleData)
		, Emitter(InModule, Frontend)
	{
	}

	UE_NONCOPYABLE(FTranslation);

	// Whether the translation was asked to stop before completing.
	bool IsCancelled() const
	{
		return CancellationToken && CancellationToken->IsCanceled();
	}

	// The settings of the translation, see MakeMaterialModuleParams.
	const FMaterialModuleParams Params;

	// Optional; cancelling it stops the translation between two expressions or after its build or its analysis. The
	// translation of a layer root sets none.
	const UE::Tasks::FCancellationToken* CancellationToken = nullptr;

	// The module being generated, and its material data.
	MIR::FModule* Module;
	FMaterialModuleData& ModuleData;

	// State shared by the build and the analysis: the build populates it, the analysis reads it back.
	FMemStackBase SharedAllocator;
	MIR::FUserData BuildUserData;

	// Records the translation's errors and editor metadata.
	FMaterialFrontend Frontend;

	// IR value emitter used by expression Build() methods.
	FMaterialEmitter Emitter;

	// The expression graph being built, which the emitter resolves inputs, outputs and subgraphs against. Created once the
	// emitter is initialized.
	TOptional<FMaterialGraph> Graph;

	// Default zero-valued material attributes aggregate.
	MIR::FValue* DefaultMaterialAggregate{};

	// Preview expression input for the material editor preview.
	FColorMaterialInput PreviewInput;

	// What the translation leaves to be published once it has ended.
	FTranslationFeedback Feedback;
};

// Returns whether the given property is a customized UV.
inline bool IsMaterialPropertyCustomizedUV(EMaterialProperty Property)
{
	return Property >= MP_CustomizedUVs0 && Property <= MP_LastCustomizedUVs;
}

// Returns whether the emitter can be initialized; reports an error when it can't. With Substrate enabled, the
// MaterialAttributes aggregate holds the Substrate data type, which only an installed Substrate translator has; the
// default one, as in a process without Engine, has none.
bool CanInitializeEmitter(FTranslation& T);

// Sets up the module, the emitter and the builder auxiliary data, everything the expression graph traversal needs.
// T.Graph must have been created.
void InitializeBuild(FTranslation& T);

// Builds the expressions on the build stack until it is empty, or until the translation is cancelled. A cancel adds an
// error to the frontend, so the caller stops as it does on an error: the expressions left on the stack have no value.
void BuildExpressionStack(FTranslation& T);

MIR::FModuleAnalysisParams MakeModuleAnalysisParams(FTranslation& T);

// Formats Frontend's errors for presentation and orders them by report index, then by message.
TArray<FTranslationError> FormatModuleErrors(const FMaterialFrontend& Frontend);

// Writes what a translation with the given settings left in Feedback: its errors to the non-null arrays and to the
// expressions they come from, and its layer stack to the material resource of the platform. Call it on the game thread,
// as the editor reads the expressions and the resource there.
void PublishTranslationFeedback(FTranslationFeedback&& Feedback, const FMaterialModuleParams& Params, TArray<FString>* OutCompileErrors, TArray<TObjectPtr<UMaterialExpression>>* OutErrorExpressions);

// Translates the material to MIR and lowers the module to HLSL, through the translation DDC unless
// Params.bForceDisableTranslationDDC is set. bOutWasCacheHit tells whether the DDC served the result. A cancelled
// translation is not stored in the DDC.
EMaterialTranslationResult TranslateMaterialToHLSL_MIR(const FTranslateMaterialParams& Params, FMaterialCompilationOutput& OutCompilationOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>& OutMaterialEnvironment, bool& bOutWasCacheHit);

// Whether the default Substrate or texture kind translator stands in for a missing one, as in a process without Engine.
// Such translations can differ from those with the installed translators, so they are cached under their own DDC keys.
bool IsUsingDefaultTranslators();

// Brings the function call expressions nested in the layer and blend functions of the material up to date with the
// functions they call, as the layers expression builds those functions without a call expression of its own that would.
// Call it on the game thread, before the expression graph is built.
void UpdateMaterialLayerFunctions(const FMaterialModuleParams& Params);

} // namespace MaterialTranslation::Private

#endif // WITH_EDITOR
