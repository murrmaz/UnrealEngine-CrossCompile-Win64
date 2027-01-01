// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "Misc/Optional.h"
#include "RHIShaderPlatform.h"
#include "Templates/FunctionFwd.h"
#include "Templates/RefCounting.h"
#include "UObject/NameTypes.h"
#include "UObject/ObjectPtr.h"

#if WITH_EDITOR

#define UE_API MATERIALBUILD_API

class FMaterialCompilationOutput;
class FMaterialUpdateContext;
class UMaterial;
class UMaterialAggregate;
class UMaterialEditorOnlyData;
class UMaterialExpression;
class UMaterialExpressionTextureBase;
class UMaterialInstance;
class UMaterialInterface;
class UObject;
class UPackage;
class UTexture;
struct FMaterialCachedExpressionData;
struct FMaterialParameterInfo;
struct FSharedShaderCompilerEnvironment;
struct FTranslateMaterialParams;
enum class EMaterialParameterType : uint8;
namespace UE::Shader { struct FValue; }

/** The default textures that new texture expressions start with. */
enum class EMaterialExpressionDefaultTexture : uint8
{
	Texture2D,
	TextureCube,
	VolumeTexture,
};

/**
 * The editor and world services the material build uses. The module that owns the worlds and the material editors
 * implements it and installs it with UE::MaterialBuild::SetEngineHost. Without one, the build runs as if no world
 * renders the materials and no editor is open.
 */
class IMaterialBuildEngineHost
{
public:
	virtual ~IMaterialBuildEngineHost() = default;

	/**
	 * Starts an update that recreates the render state of whatever uses the materials added to it when it ends.
	 * Options combines EMaterialUpdateOptions::Type flags. Returns null when nothing renders materials.
	 */
	virtual FMaterialUpdateContext* BeginMaterialUpdate(uint32 Options, EShaderPlatform ShaderPlatform) = 0;
	/** Ends an update that BeginMaterialUpdate started and releases its context. */
	virtual void EndMaterialUpdate(FMaterialUpdateContext& Context) = 0;
	virtual void AddMaterialToUpdate(FMaterialUpdateContext& Context, UMaterial& Material) = 0;
	virtual void AddMaterialInstanceToUpdate(FMaterialUpdateContext& Context, UMaterialInstance& Instance) = 0;

	virtual bool IsPlayingSessionInEditor() const = 0;

	/** Operations on the graph a material editor shows for the material. */
	virtual void ModifyMaterialGraph(UMaterial& Material) = 0;
	virtual void RebuildMaterialGraph(UMaterial& Material) = 0;
	virtual void MarkMaterialGraphPackageDirty(UMaterial& Material) = 0;

	/** Gives a loaded uncooked material that has no expressions its default ones. */
	virtual void InitExpressions(UMaterial& Material) = 0;

	virtual void RebuildMaterialInstanceEditors(UMaterial* BaseMaterial) = 0;

	/** Whether GetReachableMaterialParameters can tell which parameters a graph reaches. */
	virtual bool CanGetReachableMaterialParameters() const = 0;

	/** The parameters reachable in the graph of BaseMaterial under the static parameter values of Instance. Only when CanGetReachableMaterialParameters. */
	virtual void GetReachableMaterialParameters(const UMaterial* BaseMaterial, UMaterialInstance& Instance, TArray<FMaterialParameterInfo>& OutParameters) = 0;

	/** Tells the open material editors that Usage was set on Material. */
	virtual void OnMaterialUsageFlagsChanged(UMaterial& Material, int32 Usage) = 0;

	/** Whether Package belongs to a user module; unset when nothing can tell. */
	virtual TOptional<bool> IsUserModulePackage(const UPackage* Package) const = 0;

	/** Flushes the renderer's virtual texture cache. Render thread only. */
	virtual void FlushVirtualTextureCache() = 0;

	/**
	 * Called once the shader maps of Owners finished caching asynchronously: recaches the uniform expressions of Owners and of
	 * the materials rendering with them, and updates the primitives that captured their state while the shader maps were missing.
	 */
	virtual void PublishToRenderState(TArrayView<UMaterialInterface*> Owners) = 0;

	/** Redraws the editor viewports, e.g. once materials they show have their shader maps. */
	virtual void RedrawViewports() = 0;

	/** Tells the user that an edit to the attribute AttributeName of Aggregate would have made the aggregate contain itself, so the attribute's aggregate was cleared. */
	virtual void OnMaterialAggregateCycleCleared(const UMaterialAggregate& Aggregate, FName AttributeName) = 0;

	/** Tells the user that Expression is no longer the mesh paint default texture of its material, because another texture expression became it. */
	virtual void OnMeshPaintDefaultTextureCleared(const UMaterialExpressionTextureBase& Expression) = 0;

	/** Tells the editor that Expression changed the default value of its numeric parameter ParameterName to Value. */
	virtual void OnNumericParameterDefaultChanged(UMaterialExpression& Expression, EMaterialParameterType Type, FName ParameterName, const UE::Shader::FValue& Value) = 0;

	/** Rebuilds the graph node a material editor shows for Expression, if it has one, after its pins changed. */
	virtual void ReconstructExpressionGraphNode(UMaterialExpression& Expression) = 0;

	/** Recreates the graph node a material editor shows for Expression, if it has one, and relinks it, after its inputs or outputs changed. */
	virtual void RecreateExpressionGraphNode(UMaterialExpression& Expression) = 0;

	/**
	 * Moves the pins of the graph node a material editor shows for Expression, if it has one, to their new positions after an edit
	 * of the list they follow, so that they keep their links, and rebuilds the node. OldToNewPin has the new position of each old
	 * pin, INDEX_NONE for a removed one. It applies to the input pins, the output pins or both.
	 */
	virtual void RemapExpressionGraphPins(UMaterialExpression& Expression, TConstArrayView<int32> OldToNewPin, bool bInputPins, bool bOutputPins) = 0;

	/** Renames the subgraph a material editor shows for the composite Expression, if it has one, to Name. */
	virtual void RenameCompositeGraph(UMaterialExpression& Expression, const FString& Name) = 0;

	/**
	 * Calls Edit, which adds or removes pins of Expressions, rebuilds the graph nodes a material editor shows for them, in order,
	 * and then links the nodes of Material's graph again from the inputs of its expressions. Does nothing, and doesn't call Edit,
	 * unless all of Expressions have a node.
	 */
	virtual void EditExpressionGraphNodes(UMaterial& Material, TConstArrayView<UMaterialExpression*> Expressions, TFunctionRef<void()> Edit) = 0;

	/** Shows the current value of the property PropertyName on its pin of the graph node a material editor shows for Expression, if it has both. */
	virtual void RefreshExpressionPropertyPin(UMaterialExpression& Expression, FName PropertyName) = 0;

	/** Rebuilds the graph node a material editor shows for Expression, if it has one, and updates the expression's preview. */
	virtual void RefreshExpressionGraphNode(UMaterialExpression& Expression) = 0;

	/** Rebuilds the property windows that show Object, e.g. after an edit changed which of its properties they show. */
	virtual void ForcePropertyWindowRebuild(UObject& Object) = 0;

	/**
	 * For a material with a material cache output: adds the UV channels Expression reads to UVChannelsUsedMask, and returns
	 * whether Expression reads vertex data other than UVs.
	 */
	virtual bool IsMaterialCacheExpressionNonUVDerived(const UMaterialExpression& Expression, uint64& UVChannelsUsedMask) const = 0;

	/** The texture that stands in for one that can't be used, such as a font page with no texture. Null without Engine. */
	virtual UTexture* GetDefaultTexture() const = 0;

	/**
	 * The texture a new texture expression of kind Kind starts with, on its class default object and on every new object:
	 * the engine's default 2D, cube or volume texture. Saved expressions only write a texture that differs from it, so it must stay
	 * the same texture for content to load the same, with or without Engine. Engine's host loads it, so call it from
	 * expression constructors only. Without Engine it is null until LoadMaterialExpressionDefaultTextures runs.
	 */
	virtual UTexture* GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture Kind) = 0;

	/**
	 * For a program without Engine, whose class default objects are built before content can load. Loads the textures that
	 * GetMaterialExpressionDefaultTexture gives from then on, and sets the Texture of the texture expression class default
	 * objects to the one a new expression's constructor sets. Content then loads and saves as with Engine. Call it once after
	 * startup, before content loads. Does nothing with Engine, whose class default objects get the texture when they are built.
	 */
	virtual void LoadMaterialExpressionDefaultTextures() = 0;

	/**
	 * Translates the material of Params to HLSL with the legacy translator, which stays in Engine, for the material translation
	 * dispatcher. bOutWasCacheHit tells whether the derived data cache served the result. Without Engine there is no legacy
	 * translator: the translation reports an error on the material and fails.
	 */
	virtual bool TranslateMaterialToHLSLLegacy(const FTranslateMaterialParams& Params, FMaterialCompilationOutput& OutCompilationOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>& OutMaterialEnvironment, bool& bOutWasCacheHit) = 0;

	/**
	 * Load fixups. Each runs at most once per material load, and only for content whose version or Substrate setting needs it.
	 * The default host runs the reordering, the SM6 fix, the refraction check and the volumetric cloud usage of the
	 * post-propagate fixups; the Substrate conversion needs expression classes that Engine has, and does nothing without it.
	 * FMaterialEditorEvents runs the load conversions that need only MaterialBuild classes itself.
	 */

	/** Applies the reordering of material attribute pins since the version Material was saved with to its legacy and current inputs. */
	virtual void ReorderMaterialAttributeInputs(UMaterial& Material) = 0;

	/** Applies the fixups that come after the cached expression data of Material is built: the Substrate conversion and the volumetric cloud usage. */
	virtual void ApplyPostPropagateFixups(UMaterial& Material) = 0;

	/** Connects the SM6 input of the feature level switches among Expressions that only connect SM5. Returns whether any changed. */
	virtual bool FixFeatureLevelNodesForSM6(TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions) = 0;

	/** Whether the refraction input of Material is connected, also through the material attributes nodes that feed it. */
	virtual bool IsRefractionPinPluggedIn(UMaterial& Material) = 0;

	/** Sets which Substrate properties the graph in EditorOnly connects in CachedExpressionData. Called only with Substrate enabled. */
	virtual void UpdateSubstratePropertyConnectedMask(UMaterialEditorOnlyData& EditorOnly, FMaterialCachedExpressionData& CachedExpressionData) = 0;
};

namespace UE::MaterialBuild
{
	/** The installed host, or one that does nothing when none is installed. */
	UE_API IMaterialBuildEngineHost& GetEngineHost();

	/** Installs Host; null puts back the one that does nothing. */
	UE_API void SetEngineHost(IMaterialBuildEngineHost* Host);
}

#undef UE_API

#endif // WITH_EDITOR
