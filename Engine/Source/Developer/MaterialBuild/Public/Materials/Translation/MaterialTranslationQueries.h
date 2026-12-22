// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "MaterialShared.h"
#include "MaterialValueType.h"
#include "Materials/MaterialDefinitions.h"
#include "Materials/MaterialExpressionEnums.h"
#include "Materials/MaterialProperty.h"
#include "MIR/MIRCommon.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRTypes.h"
#include "Misc/Optional.h"
#include "RHIDefinitions.h"
#include "RHIFeatureLevel.h"
#include "RHIShaderPlatform.h"
#include "Templates/Function.h"
#include "UObject/NameTypes.h"
#include "UObject/ObjectPtr.h"

#define UE_API MATERIALBUILD_API

class UMaterialFunctionInterface;
class UMaterialInterface;
class UObject;
class UTexture;
enum class EMaterialExpressionPrecision : uint8;
enum class EPositionOrigin : uint8;
struct FMaterialAnalysisResult;

namespace MIR
{
	class FModule;
	struct FAggregate;
	struct FBranch;
	struct FInstruction;
	struct FRootOutput;
	struct FValue;
}

// Whether a material output is computed per-vertex or per-pixel.
enum class EMaterialOutputFrequency
{
	PerVertex,
	PerPixel,
};

// Kinds of frontend objects: assets the code reads members of, which have no value in the generated code.
enum class EMaterialObject : uint8
{
	// e.g. Weather.WindSpeed
	ParameterCollection,

	// e.g. Surface.Sample(UV)
	MaterialCacheTag,

	// e.g. Landscape.Sample(UV)
	RuntimeVirtualTexture,

	// e.g. Gradient.Sample(Time)
	CurveAtlasRow,
};

// A frontend object. Only its members are read; the object itself reaching the generated code is an error.
struct FMaterialObject
{
	EMaterialObject Kind = EMaterialObject::ParameterCollection;

	// A UMaterialParameterCollection, UMaterialCacheVirtualTextureTag (null for the default tag), URuntimeVirtualTexture
	// or UCurveLinearColorAtlas.
	UObject* Asset = nullptr;

	// The material parameter the object comes from, so instances can override it. NAME_None if none.
	FName ParameterName;

	// The row (float) of a curve atlas row, null for other kinds.
	MIR::FValue* Value = nullptr;

	MIR::EPrecisionFlags Precision = MIR::EPrecisionFlags::None;
};

// Material output a root output implements.
struct FMaterialOutputInfo
{
	// The material property set, MP_CustomOutput for custom outputs.
	EMaterialProperty Property;

	// Whether the output is evaluated per-vertex or per-pixel.
	EMaterialOutputFrequency Frequency;
};

// Models a group of custom outputs.
// Custom outputs are user-created and supplement the base outputs in the material (Normal, BaseColor, etc).
struct FMaterialCustomOutputGroup
{
	// Name of the custom output group, e.g. "TangentOutput".
	FStringView Name;

	// The number of declared output slots in this group, including any that were skipped by the caller.
	int32 NumOutputs;

	// The number of slots actually emitted for this group.
	// May be less than NumOutputs when callers passed empty FValueRefs into SetCustomOutputs to skip slots.
	int32 NumEmittedOutputs;

	// The index in GetCustomOutputs() of the first output in this group, e.g. "TangentOutput0".
	int32 CustomOutputInstructionsBegin;

	// The group's own entry point, or INDEX_NONE when evaluated in the stage entry point.
	int32 EntryPointIndex = INDEX_NONE;
};

// Description of a single custom output.
struct FMaterialCustomOutput
{
	// Name of the individual custom output, e.g. "TangentOutput0".
	FStringView Name;

	// Type of the custom output value.
	MIR::FType Type;

	// Whether this output is evaluated per-vertex or per-pixel.
	EMaterialOutputFrequency Frequency;

	// The output's own entry point evaluated by its getter, or INDEX_NONE when evaluated in the stage entry point.
	int32 EntryPointIndex = INDEX_NONE;

	// Slot index within the owning custom output group.
	int32 Index = 0;

	// Root output instruction emitted for this custom output.
	const MIR::FRootOutput* Output = nullptr;
};

// Read-only queries and introspection of material translation types, MIR values, and built modules.
namespace MaterialTranslation
{

/*--------------------------------- Type, enum & platform queries --------------------------------*/

// The precision request the precision setting of an expression stands for.
UE_API MIR::EPrecisionFlags GetPrecisionFlags(EMaterialExpressionPrecision Precision);

// The feature level a Feature Level Switch selects on ShaderPlatform: its parent's for a preview platform.
UE_API ERHIFeatureLevel::Type GetFeatureLevelToCompile(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel);

// The shading path a Shading Path Switch selects on ShaderPlatform.
UE_API ERHIShadingPath::Type GetShadingPathToCompile(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel);

// Returns true if LWCs are enabled in the engine (r.MaterialEditor.LWCEnabled).
UE_API bool IsLWCEnabled();

// Maps a vector/position transform source or operation to a common basis (e.g. world, local, tangent).
UE_API EMaterialCommonBasis GetMaterialCommonBasis(EMaterialVectorCoordTransformSource X);
UE_API EMaterialCommonBasis GetMaterialCommonBasis(EMaterialVectorCoordTransform X);
UE_API EMaterialCommonBasis GetMaterialCommonBasis(EMaterialPositionTransformSource X);

// Maps the specified position origin to its corresponding EWorldPositionIncludedOffsets value with an include offsets option.
UE_API EWorldPositionIncludedOffsets GetWorldPositionTypeWithOrigin(EPositionOrigin PositionOrigin, bool IncludeOffsets = true);

// Returns a human readable name (en-US) for the specified position origin enumeration value.
UE_API FName GetWorldPositionInputName(EPositionOrigin PositionOrigin);

// Returns the value type of a texture property with the specified texture value type, e.g. MCT_Float3 for Volume textures.
UE_API EMaterialValueType GetTexturePropertyValueType(EMaterialValueType TextureType);

// Returns the material value type represented by a texture object.
UE_API EMaterialValueType GetTextureMaterialValueType(const UObject* TextureObject);

// Inverse of FMaterialEmitter::TypeFromMaterialValue. Returns the EMaterialValueType that best matches the given MIR
// type, or MCT_Unknown when no exact mapping exists.
UE_API EMaterialValueType MaterialValueTypeFromMIRType(MIR::FType Type);

// Whether layer InLayerIndex of a layer stack is built: it has a function and is enabled. A layer with no recorded state counts as enabled.
UE_API bool IsMaterialLayerActive(TConstArrayView<TObjectPtr<UMaterialFunctionInterface>> InLayers, TConstArrayView<bool> InLayerStates, int32 InLayerIndex);

/*------------------------------ MIR value, aggregate & object queries ---------------------------*/

// Returns the texture object represented by a texture value, when one exists.
UE_API UObject* GetTextureObject(MIR::FValueRef Value);

// Returns the uniform texture reference represented by a texture value.
UE_API MIR::FValueRef GetTextureUniformValue(MIR::FValueRef Value);

// The type of the objects of Kind, e.g. FMaterialCacheTag.
UE_API MIR::FType GetObjectType(EMaterialObject Kind);

// The object of Kind Value is, null if it is none.
UE_API const FMaterialObject* GetObject(MIR::FValueRef Value, EMaterialObject Kind);

// Returns the MaterialAttributes aggregate declared in Module.
UE_API const MIR::FAggregate* GetMaterialAttributesAggregate(const MIR::FModule& Module);

// FHairAttributes, the struct of the attributes of a hair strand. Shared by every module.
UE_API const MIR::FAggregate* GetHairAttributesAggregate();

/*------------------------------ Module output & introspection queries ---------------------------*/

// Builds a MIR module for Material on ShaderPlatform (expression graph and root outputs) without running module
// analysis, HLSL lowering, or publishing feedback. When bForceRecompileIfMissing is true, ensures a material resource
// exists via ForceRecompileForRendering().
UE_API bool BuildMaterialModule(UMaterialInterface& Material, EShaderPlatform ShaderPlatform, MIR::FModule& OutModule, bool bForceRecompileIfMissing = false);

// Returns the material output the given root output of Module implements, or null if it implements none.
UE_API const FMaterialOutputInfo* FindOutputInfo(const MIR::FModule& Module, const MIR::FInstruction* Output);

// Returns the custom output groups emitted into Module.
UE_API TConstArrayView<FMaterialCustomOutputGroup> GetCustomOutputGroups(const MIR::FModule& Module);

// Returns the custom outputs emitted into Module, see FMaterialCustomOutputGroup::CustomOutputInstructionsBegin.
UE_API TConstArrayView<FMaterialCustomOutput> GetCustomOutputs(const MIR::FModule& Module);

// TODO: Investigate whether these subgraph walker APIs and overlapping traversal logic from core MIR analysis
// (e.g. component-mask propagation, stage crossing, loop feedback, and graph-function traversal) can be refactored
// into a shared MIR-core walker API used by both core MIR analysis and external introspection/tooling callers.
// Visitor invoked once per unique (Value, Stage) pair; returning false stops traversal early.
using FValueVisitorFn = TFunctionRef<bool(const MIR::FValue*, MIR::EStage)>;

// Optional branch hook for WalkValueSubgraph: given a MIR::FBranch, return the single arm to follow
// (skipping ConditionArg and the other arm), or nullptr to follow all inputs as usual.
using FSelectBranchArmFn = TFunctionRef<const MIR::FValue*(const MIR::FBranch*)>;

// Walks the read-only backward dependency subgraph reachable from RootValue in RootStage.
// Tracks per-(Value, Stage) component masks so unused vector/compound components do not spuriously traverse
// unrelated channels, crosses vertex interpolators into Stage_Vertex, traverses graph-function bodies,
// and resolves loop iteration-value component feedback.
UE_API void WalkValueSubgraph(const MIR::FModule& Module, const MIR::FValue* RootValue, MIR::EStage RootStage, FValueVisitorFn Visitor, TOptional<FSelectBranchArmFn> SelectBranchArm = {});

// Convenience wrapper that looks up Property's root output in Module and walks its value subgraph.
UE_API void WalkMaterialProperty(const MIR::FModule& Module, EMaterialProperty Property, FValueVisitorFn Visitor, TOptional<FSelectBranchArmFn> SelectBranchArm = {});

// Returns the root output instruction emitted for Property in Module, or null if none was emitted.
UE_API const MIR::FRootOutput* FindPropertyOutput(const MIR::FModule& Module, EMaterialProperty Property, MIR::EStage* OutStage = nullptr);

// Returns the root output instruction emitted for a custom output (FunctionName + OutputIndex) in Module, or null if none was emitted.
// FunctionName may be either the bare group name (e.g. "ClearCoatBottomNormal") or the "Get"-prefixed UMaterialExpressionCustomOutput::GetFunctionName().
UE_API const MIR::FRootOutput* FindCustomOutput(const MIR::FModule& Module, FStringView FunctionName, int32 OutputIndex, MIR::EStage* OutStage = nullptr);

// Returns the texture object referenced by Value in Module, including texture-derived primitive uniforms
// (e.g. TextureSize, TexelSize). Resolves runtime texture parameter overrides on MaterialInterface
// (or the module's MaterialInterface when null).
UE_API UObject* GetReferencedTextureObject(const MIR::FModule& Module, const MIR::FValue* Value, const UMaterialInterface* MaterialInterface = nullptr);

struct FMaterialAnalysisOptions
{
	// When true, runtime pass/quality switches (GIReplace, ShadowReplace, RayTracingQualitySwitch,
	// ReflectionCapturePassSwitch) follow only their default/normal arm.
	bool bDefaultRuntimeSwitchBranchesOnly = false;
};

struct FMaterialPrimitiveDataUsage
{
	// ObjectLocalBounds, InstanceLocalBounds, PreSkinnedLocalBounds, or custom HLSL reading LocalObjectBounds.
	bool bUsesLocalBounds = false;

	// ActorWorldPosition, ObjectWorldPosition, ObjectOrientation, ObjectRadius, or ObjectBounds.
	bool bUsesWorldSpaceData = false;

	// CustomPrimitiveData reads.
	bool bUsesCustomPrimitiveData = false;

	// Coordinate-space transforms (Transform / TransformPosition between distinct bases).
	bool bUsesCoordinateTransform = false;

	bool UsesAny() const { return bUsesLocalBounds || bUsesWorldSpaceData || bUsesCustomPrimitiveData || bUsesCoordinateTransform; }
};

// Analyzes the MIR dependency subgraph of Property in an already-built Module.
UE_API void AnalyzeMaterialProperty(const MIR::FModule& Module, EMaterialProperty Property, FMaterialAnalysisResult& OutResult, FMaterialPrimitiveDataUsage* OutPrimitiveData = nullptr, const FMaterialAnalysisOptions& Options = {});

// Analyzes the MIR dependency subgraph of a custom output (FunctionName + OutputIndex) in an already-built Module.
UE_API void AnalyzeMaterialCustomOutput(const MIR::FModule& Module, FStringView FunctionName, int32 OutputIndex, FMaterialAnalysisResult& OutResult, FMaterialPrimitiveDataUsage* OutPrimitiveData = nullptr, const FMaterialAnalysisOptions& Options = {});

// Returns whether Property's MIR dependency subgraph in Module references Texture
// (directly, through texture-derived uniforms such as TextureSize/TexelSize, through a
// texture collection, or via a runtime parameter override on MaterialInterface).
UE_API bool IsTextureReferencedByProperty(const MIR::FModule& Module, EMaterialProperty Property, const UTexture* Texture, const UMaterialInterface* MaterialInterface = nullptr);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
