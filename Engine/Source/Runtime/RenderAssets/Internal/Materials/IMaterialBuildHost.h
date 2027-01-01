// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "HAL/CriticalSection.h"
#include "Misc/Guid.h"
#include "Misc/StringBuilder.h"
#include "RHIDefinitions.h"
#include "RHIFeatureLevel.h"
#include "RHIShaderPlatform.h"
#include "Templates/Function.h"
#include "Templates/RefCounting.h"
#include "Templates/SharedPointer.h"
#include "UObject/SoftObjectPtr.h"
#include "UObject/TopLevelAssetPath.h"

#define UE_API RENDERASSETS_API

class FArchive;
class FMaterial;
class FMaterialCompiler;
class FMaterialEmitter;
class FMaterialResource;
class FMaterialShaderMapId;
class FMaterialUpdateContext;
class FObjectPreSaveContext;
class FProperty;
class FReferenceCollector;
class FShaderParametersMetadata;
class FTransactionObjectEvent;
class UClass;
class UMaterial;
class UMaterialExpression;
class UMaterialFunction;
class UMaterialFunctionInterface;
class UMaterialFunctionInterfaceEditorOnlyData;
class UMaterialInstance;
class UMaterialInstanceConstant;
class UMaterialInterface;
class UObject;

enum class EMaterialTranslateValidationFlags : uint32;
enum EMaterialProperty : int;

struct FExpressionInput;
struct FMaterialAttributesInput;
struct FMaterialLayerPalette;
struct FMaterialParameterInfo;
struct FMaterialShaderParameters;
struct FPreshaderStats;
struct FPropertyChangedEvent;
struct FShaderCompilerEnvironment;
struct FSubstrateOperator;

namespace UE::Materials
{

/**
 * Non-runtime material shader build / DDC / editor-data host interface.
 * Registered by Engine (and later MaterialBuild/RenderCooker) when shader compilation is available.
 * When no build host is installed, IsMaterialMapDDCEnabled() returns false (never attempts compilation on PostLoad).
 */
class IMaterialBuildHost
{
public:
	virtual bool IsMaterialMapDDCEnabled() = 0;
	virtual bool IsShaderCompilationSkipped() = 0;
	virtual bool AreShaderErrorsFatal() = 0;
	virtual void FinishAllShaderCompilation() = 0;

#if WITH_EDITORONLY_DATA
	// UMaterial / UMaterialInstance editor-only data hooks
	virtual void Material_AddBuildDataReferencedObjects(UMaterial& Material, FReferenceCollector& Collector) = 0;
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	virtual void FMaterialResource_GatherExpressionsForCustomInterpolators(const FMaterialResource& Resource, TArray<UMaterialExpression*>& OutExpressions) = 0;

	// UMaterialFunction hooks that need Engine: the preview material and the editor's graph. MaterialBuild's
	// FMaterialFunctionEditorFunctions reads the function's expressions.
	virtual void MaterialFunction_PostEditChangeProperty(UMaterialFunction& Function, FPropertyChangedEvent& PropertyChangedEvent) = 0;
	virtual UMaterialInterface* MaterialFunction_GetPreviewMaterial(UMaterialFunction& Function) = 0;

	// FMaterial & FMaterialResource bodies that need Engine code: the HLSL material translator, the preshader debug printer or
	// UMaterial's Engine build data. Translation (MaterialTranslation::TranslateMaterial) and the cache and compile path are in
	// MaterialBuild, behind IMaterialCompileHost.
	virtual bool FMaterial_GetMaterialExpressionSource(FMaterial& Material, FString& OutSource) = 0;
	virtual void FMaterial_GetPreshaderStats(const FMaterial& Material, FPreshaderStats& OutStats) = 0;

	virtual EMaterialTranslateValidationFlags FMaterialResource_GetMaterialTranslateValidationFlags(const FMaterialResource& Resource) = 0;
	virtual bool FMaterialResource_CheckInValidStateForCompilation(const FMaterialResource& Resource, FMaterialCompiler* Compiler) = 0;
	virtual int32 FMaterialResource_CompilePropertyAndSetMaterialProperty(const FMaterialResource& Resource, EMaterialProperty Property, FMaterialCompiler* Compiler, EShaderFrequency OverrideShaderFrequency, bool bUsePreviousFrameTime) = 0;
	virtual int32 FMaterialResource_CompileCustomAttribute(const FMaterialResource& Resource, const FGuid& AttributeID, FMaterialCompiler* Compiler) = 0;

	// Adds what identifies the code of the material layer palette InPalette to InOutId.
	virtual void AppendMaterialLayerPaletteToShaderMapId(FMaterialLayerPalette const& InPalette, FMaterialShaderMapId& InOutId) = 0;

	// FMaterialAsyncCacheTracker hooks
	virtual void AsyncCache_FinishPendingFor(const UMaterialInterface& Interface) = 0;
	virtual bool AsyncCache_HasPendingShaderMaps(const UMaterialInterface& Interface) = 0;
	virtual bool AsyncCache_HasPendingDependency(const UMaterialInterface& Interface) = 0;
	virtual bool AsyncCache_IsPending(const FMaterial& Material) = 0;
	virtual bool AsyncCache_DeferShaderMapDerivedData(UMaterialInterface& Interface, bool* bOutKeepCurrent) = 0;
	virtual void AsyncCache_CancelForEdit(const UObject& Object) = 0;
	virtual bool AsyncCache_PrepareForResourceCache(UMaterialInterface& Interface, bool bCanRegenerateBaseId) = 0;
	virtual void AsyncCache_NotifyResourcesCached(const UMaterialInterface& Interface) = 0;
	virtual bool AsyncCache_EnterAllowPendingScope() = 0;
	virtual void AsyncCache_LeaveAllowPendingScope(bool bActive) = 0;
	virtual bool AsyncCache_EnterResourceCacheScope(const UMaterialInterface& Owner) = 0;
	virtual void AsyncCache_LeaveResourceCacheScope(const UMaterialInterface& Owner, bool bAddedOwner) = 0;

	// UMaterialFunctionInterface / UMaterial / UMaterialInstance editor hooks
	virtual void MaterialFunctionInterface_ForceRecompileForRendering(UMaterialFunctionInterface& Function, FMaterialUpdateContext& UpdateContext, UMaterial* InPreviewMaterial) = 0;

	virtual bool Material_CanEditChange(const UMaterial& Material, const FProperty* InProperty) = 0;
	virtual void Material_PostEditChangeProperty(UMaterial& Material, FPropertyChangedEvent& PropertyChangedEvent) = 0;
	virtual void Material_PreSaveEditor(UMaterial& Material, FObjectPreSaveContext ObjectSaveContext) = 0;

	virtual bool MaterialInstance_CanEditChange(const UMaterialInstance& Instance, const FProperty* InProperty) = 0;
	virtual void MaterialInstance_PostEditChangeProperty(UMaterialInstance& Instance, FPropertyChangedEvent& PropertyChangedEvent) = 0;
	virtual void MaterialInstance_PreEditUndo(UMaterialInstance& Instance) = 0;
	virtual void MaterialInstance_PostEditUndo(UMaterialInstance& Instance) = 0;
	virtual void MaterialInstance_PostTransacted(UMaterialInstance& Instance, const FTransactionObjectEvent& TransactionEvent) = 0;
	virtual void MaterialInstance_PreSaveEditor(UMaterialInstance& Instance, FObjectPreSaveContext ObjectSaveContext) = 0;

	virtual void RegenerateMICParameterStateId(UMaterialInstanceConstant& MIC) = 0;

	// UMaterialExpression and expression input bodies that need the legacy material compiler, the material IR emitter, the
	// material editor graph, the expression settings or a concrete expression class. Without Engine nothing compiles or
	// builds, no graph node exists and every expression class is permitted.

	/** Reports Message as a compile error to Compiler and returns the error code chunk (INDEX_NONE). */
	virtual int32 MaterialCompiler_Error(FMaterialCompiler& Compiler, const TCHAR* Message) = 0;

	/** UMaterialExpression::SubstrateGenerateMaterialTopologyTree for the deprecated overload taking the compiler. */
	virtual FSubstrateOperator* MaterialExpression_SubstrateTopologyFromCompiler(UMaterialExpression& Expression, FMaterialCompiler& Compiler, UMaterialExpression* Parent, int32 OutputIndex) = 0;

	/** UMaterialExpression::Build when the expression class doesn't implement it: reports it as unsupported. */
	virtual void MaterialExpression_BuildUnsupported(UMaterialExpression& Expression, FMaterialEmitter& Emitter) = 0;

	/** FExpressionInput::Compile of an input that is connected to an expression. */
	virtual int32 ExpressionInput_Compile(FExpressionInput& Input, FMaterialCompiler& Compiler) = 0;

	/** FMaterialAttributesInput::CompileWithDefault: compiles attribute AttributeID of the connected attributes, or its default. */
	virtual int32 MaterialInput_CompileWithDefault(FMaterialAttributesInput& Input, FMaterialCompiler& Compiler, const FGuid& AttributeID) = 0;

	/** Whether the expression settings permit creating expressions of Class. */
	virtual bool IsExpressionClassPermitted(const UClass& Class) = 0;

	/**
	 * The edit-time part of UMaterialExpression::PostEditChangeProperty, after the owning material or function has been
	 * told to recompile: updates the graph node pins that show the changed property, validates a changed parameter name,
	 * shows a changed Desc as the comment bubble, and flags the node's preview for an update.
	 */
	virtual void MaterialExpression_PostEditChangeProperty(UMaterialExpression& Expression, FPropertyChangedEvent& PropertyChangedEvent) = 0;

	/** Sets OutTitle to the full title of Expression's graph node and returns true, or returns false if it has none. */
	virtual bool MaterialExpression_GetGraphNodeTitle(const UMaterialExpression& Expression, FString& OutTitle) = 0;
#endif // WITH_EDITOR

protected:
	~IMaterialBuildHost() = default;
};

UE_API void SetMaterialBuildHost(IMaterialBuildHost* Host);
UE_API IMaterialBuildHost& GetMaterialBuildHost();

} // namespace UE::Materials

#undef UE_API
