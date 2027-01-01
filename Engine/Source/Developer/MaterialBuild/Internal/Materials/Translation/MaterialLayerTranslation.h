// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "MaterialShared.h"
#include "Materials/Translation/MaterialReferencedTextures.h"
#include "RHIShaderPlatform.h"
#include "UObject/ObjectMacros.h"
#include "UObject/ObjectPtr.h"

#if WITH_EDITOR
#include "MIR/MIREmitter.h"
#include "MIR/MIRTypes.h"
#include "MIR/MIRValues.h"
#endif

#include "MaterialLayerTranslation.generated.h"

#define UE_API MATERIALBUILD_API

class FMaterialEmitter;
class ITargetPlatform;
class UMaterialExpression;
class UMaterialFunctionInterface;
namespace UE::MaterialLayers { struct FLayerSignature; }

#if WITH_EDITORONLY_DATA

// How to fill the buffer of a layer: the uniforms the layer reads, and the textures they refer to.
// It is what the layer table data of the translation registered.
USTRUCT()
struct FMaterialLayerUniformLayout
{
	GENERATED_BODY()

	// The numeric parameters, preshader, textures and virtual texture stacks of the layer.
	// Not reflected, it holds no object references (textures are referenced by index into ReferencedTextures).
	// It holds no parameter collections, they are bound by the material the layer ends up in.
	FMaterialUniformTable UniformTable;

	// The textures and texture collections the texture indices of UniformTable point into.
	// The layer owns this list, it is not the referenced textures of any material.
	UPROPERTY()
	FMaterialReferencedTextures ReferencedTextures;

	// The number of virtual texture feedback requests the layer makes.
	UPROPERTY()
	int32 NumVirtualTextureFeedbackRequests = 0;
};

// The result of translating one layer root on its own.
//
// It references the textures of the layer, and does not keep them alive on its own: an owner that keeps it holds it as a
// UPROPERTY, or reports it from its AddReferencedObjects with
// Collector.AddPropertyReferencesWithStructARO(FMaterialLayerTranslation::StaticStruct(), &Translation). Members added
// here that reference objects must be UPROPERTYs, so that both ways keep reporting them.
USTRUCT()
struct FMaterialLayerTranslation
{
	GENERATED_BODY()

	UPROPERTY()
	FMaterialLayerUniformLayout UniformLayout;
};

#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

// Parameters for translating a layer root.
struct FTranslateMaterialLayerParams
{
	// The material function translated as the root of the graph, typically a layer or blend function instance. Its
	// single output must be a MaterialAttributes value, and its parameter overrides apply to the whole graph.
	UMaterialFunctionInterface* LayerRoot = nullptr;

	EShaderPlatform ShaderPlatform = SP_NumPlatforms;
	const ITargetPlatform* TargetPlatform = nullptr;
	EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Num;

	// Optional, populated with error strings and offending expressions on failure.
	TArray<FString>* OutCompileErrors = nullptr;
	TArray<TObjectPtr<UMaterialExpression>>* OutErrorExpressions = nullptr;
};

namespace MaterialTranslation
{

// Translates a layer on its own against a trivial root material.
// The result only depends on the layer and the translation target, not on the material the layer ends up in.
// Returns whether the translation succeeded, on failure any non-null Out* array in InParams is populated with error details.
// Exported for Engine's layer translation tests.
UE_API bool TranslateMaterialLayer(FTranslateMaterialLayerParams const& InParams, FMaterialLayerTranslation& OutTranslation);

// Begins the body of a material layer, the compute stage graph function "InName(int Buffer, InParameters...)".
// The uniforms emitted until EndMaterialLayer go to the uniform table of the layer, and their reads print as dynamic
// layer accessor calls on Buffer. Layers do not nest and cannot declare graph functions. Returns null after reporting an error.
UE_API MIR::FFunction* BeginMaterialLayer(FMaterialEmitter& InOutEm, FStringView InName, MIR::FType InReturnType, TConstArrayView<MIR::FFunctionParameter> InParameters = {});

// Ends the layer InLayer, returning InReturnValue when it is set and not poison. Returns whether the body returned.
UE_API bool EndMaterialLayer(FMaterialEmitter& InOutEm, MIR::FFunction* InLayer, MIR::FValueRef InReturnValue);

// Returns whether a material translated for InShaderPlatform can run the layers of a material layer palette. Layers
// reach their uniform buffer and their textures through bindless indices, so the platform must use bindless resources
// for its materials. Exported for Engine's palette translation tests.
UE_API bool SupportsMaterialLayerDispatch(EShaderPlatform InShaderPlatform);

// Records the root-scope Dynamic Layers expression of the material. Returns false when a different Dynamic Layers
// expression already registered in this translation.
bool RegisterDynamicLayersExpression(FMaterialEmitter& InOutEm, UMaterialExpression const& InExpression);

// Returns the value of the stack of layers of the material layer palette over InInput, a value of the aggregate
// InPayloadAggregate, passing InReadOnly to the layers that read a value of InReadOnlyAggregate. Builds the palette
// entries on demand against InSignature. Returns null when the material has no palette to dispatch to, or a poison value
// on error.
MIR::FValueRef EmitMaterialLayerDispatch(FMaterialEmitter& InOutEm, UE::MaterialLayers::FLayerSignature const& InSignature, MIR::FAggregate const* InPayloadAggregate, MIR::FValueRef InInput, MIR::FValueRef InReadOnly, MIR::FAggregate const* InReadOnlyAggregate);

} // namespace MaterialTranslation

#endif // WITH_EDITOR

#undef UE_API
