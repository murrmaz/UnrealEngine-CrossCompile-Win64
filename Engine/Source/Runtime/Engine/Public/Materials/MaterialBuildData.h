// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "Materials/Material.h"
#include "Math/Color.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Templates/Casts.h"
#include "Templates/Function.h"
#include "Templates/RefCounting.h"

#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#endif

#include "MaterialBuildData.generated.h"

#define UE_API ENGINE_API

enum EMaterialShadingModel : int;
enum EShaderPlatform : uint16;
class FMaterialCompiler;
class FMaterialShaderMap;
class FMaterialShaderMapId;
class ITargetPlatform;
class UFont;
class UMaterialExpression;
class UMaterialExpressionCustomOutput;
class UMaterialExpressionFunctionOutput;
class UMaterialExpressionStaticBoolParameter;
class UMaterialFunctionInterface;
class UMaterialGraph;
class UMaterialInterface;
class URuntimeVirtualTexture;
class USparseVolumeTexture;
class UTexture;
class UTextureCollection;
class UToonProfile;
struct FMaterialBuildData;
struct FMaterialParameterMetadata;
struct FPropertyChangedEvent;
struct FStaticParameterSet;

// EMaterialStaticSwitchBranchOverride is declared in MaterialBuild, which only editor builds have
#if WITH_EDITOR
enum class EMaterialStaticSwitchBranchOverride : uint8;
#endif // WITH_EDITOR

namespace UE::MaterialBuild
{
#if WITH_EDITOR
	/** Builds a map from UMaterialInterface name to the shader maps that are needed for rendering on the given platform. */
	UE_API void CompileMaterialsForRemoteRecompile(
		const TArray<UMaterialInterface*>& MaterialsToCompile,
		EShaderPlatform ShaderPlatform,
		ITargetPlatform* TargetPlatform,
		TMap<FString, TArray<TRefCountPtr<FMaterialShaderMap>>>& OutShaderMaps);

	/**
	 * Connects the specified output of the expression to the passed material for previewing.
	 * @param ShadingModelOverride When set, it is used for every output type except Substrate material, whose BSDF defines the shading model.
	 *  When unset, scalar/vector outputs preview Unlit and Material Attributes outputs preview Default Lit.
	 */
	UE_API void ConnectExpressionToPreviewMaterial(UMaterialExpression* Expression, UMaterial* InMaterial, int32 OutputIndex, TOptional<EMaterialShadingModel> ShadingModelOverride = {});

	/**
	 * Return whether the provided expression node is a parameter.
	 *
	 * @param	Expression	The expression node to inspect.
	 */
	UE_API bool IsParameter(const UMaterialExpression* Expression);

	/**
	 * Return whether the provided expression node is a dynamic parameter.
	 *
	 * @param	Expression	The expression node to inspect.
	 */
	UE_API bool IsDynamicParameter(const UMaterialExpression* Expression);

	struct FLayersInterfaces
	{
		TConstArrayView<UMaterialFunctionInterface*> Layers;
		TConstArrayView<UMaterialFunctionInterface*> Blends;
	};

	UE_API UMaterialFunctionInterface* GetExpressionFunctionPointer(const UMaterialExpression* Expression);
	UE_API TOptional<FLayersInterfaces> GetExpressionLayers(const UMaterialExpression* Expression);
#endif // WITH_EDITOR
}

#if WITH_EDITORONLY_DATA

/**
 * The material editor's graph for UMaterial. It is editor UI state, kept apart from the build data in FMaterialBuildData.
 */
UPARTIAL(UMaterial)
struct FMaterialGraphData
{
	GENERATED_BODY()

	/** EdGraph based representation of the Material. Not a UPROPERTY: UMaterial reports it to GC through Material_AddBuildDataReferencedObjects. */
	TObjectPtr<UMaterialGraph> MaterialGraph = nullptr;
};

/**
 * The UMaterial build members that need Engine: the expression subclasses, the legacy compiler, Substrate and the parameter
 * bookkeeping. The state they work on is in FMaterialBuildData.
 */
UPARTIAL(UMaterial)
struct FMaterialBuildEngineData
{
	GENERATED_BODY()

	/** Return true if the material supports shading model override. */
	UE_API bool SupportsShadingModelOverride() const;

#if WITH_EDITOR
	/** Builds a map with Guids as keys and Expressions as values. */
	UE_API void BuildExpressionParametersGuidsMap(TMap<FGuid, TObjectPtr<UMaterialExpression>>& OutExpressionMap);

	/**
	 * Attempt to find a expression by its GUID.
	 */
	template<typename ExpressionType>
	ExpressionType* FindExpressionByGUID(const FGuid& InGUID)
	{
		if (InGUID.IsValid())
		{
			return Cast<ExpressionType>(FindExpressionByGUIDInternal(InGUID, ExpressionType::StaticClass()));
		}
		return nullptr;
	}

	/** Get all expressions of the requested type, recursing through any function expressions in the material */
	template<typename ExpressionType>
	void GetAllExpressionsInMaterialAndFunctionsOfType(TArray<ExpressionType*>& OutExpressions) const
	{
		GetOwner().GetPartial<FMaterialBuildData>().ForEachExpressionInMaterialAndFunctions([&OutExpressions](UMaterialExpression* Expression)
		{
			if (ExpressionType* ExpressionOfType = Cast<ExpressionType>(Expression))
			{
				OutExpressions.Add(ExpressionOfType);
			}
			return true;
		});
	}

	/* Returns any UMaterialExpressionFunctionOutput expressions */
	UE_API void GetAllFunctionOutputExpressions(TArray<class UMaterialExpressionFunctionOutput*>& OutFunctionOutputs) const;
	UE_API void GetAllExpressionsForCustomInterpolators(TArray<class UMaterialExpression*>& OutExpressions) const;

	/**
	 * Checks that no pre-compilation errors have been detected and if so it reports them using specified compiler.
	 * @return whether no errors occurred.
	 */
	UE_API bool CheckInValidStateForCompilation(class FMaterialCompiler* Compiler) const;

	/** Collect all material expressions fomr this material and all its functions and figure out which possible shading models exist in this material */
	UE_API void RebuildShadingModelField();

	/**
	 *	Get all referenced expressions (returns the chains for all properties).
	 *
	 *	@param	OutExpressions						The array to fill in all of the expressions.
	 *	@param	InStaticParameterSet				Optional static parameter set - if supplied only walk the StaticSwitch branches according to it.
	 *	@Param	InFeatureLevel						Optional feature level - if supplied, only walk FeatureLevelSwitch branches according to it.
	 *	@Param	InQuality							Optional quality switch - if supplied, only walk QualitySwitch branches according to it.
	 *	@Param	InShadingPath						Optional shading path switch - if supplied, only walk ShadingPathSwitch branches according to it.
	 *  @Param	bInRecurseIntoMaterialFunctions		Optional enable recursion into Material Functions - if true, will also return expressions from inside of MaterialFunctions.
	 *  @Param	InMobileCustomOutputExpressionTypesToQuery	Optional a list of material expression custom output types to include in the query on mobile devices.  On non-mobile devices, all custom output types are queried.
	 *
	 *	@return	bool					true if successful, false if not.
	 */
	UE_API bool GetAllReferencedExpressions(TArray<UMaterialExpression*>& OutExpressions, struct FStaticParameterSet* InStaticParameterSet,
		ERHIFeatureLevel::Type InFeatureLevel = ERHIFeatureLevel::Num, EMaterialQualityLevel::Type InQuality = EMaterialQualityLevel::Num, ERHIShadingPath::Type InShadingPath = ERHIShadingPath::Num, const bool bInRecurseIntoMaterialFunctions = false, TSet<UClass*>* InMobileCustomOutputExpressionTypesToQuery = nullptr);

	/**
	 *	Get the expression chain for the given property (ie fill in the given array with all expressions in the chain).
	 *
	 *	@param	InProperty							The material property chain to inspect, such as MP_BaseColor.
	 *	@param	OutExpressions						The array to fill in all of the expressions.
	 *	@param	InStaticParameterSet				Optional static parameter set - if supplied only walk the StaticSwitch branches according to it.
	 *	@Param	InFeatureLevel						Optional feature level - if supplied, only walk FeatureLevelSwitch branches according to it.
	 *	@Param	InQuality							Optional quality switch - if supplied, only walk QualitySwitch branches according to it.
	 *	@Param	InShadingPath						Optional shading path switch - if supplied, only walk ShadingPathSwitch branches according to it.
	 *  @Param	bInRecurseIntoMaterialFunctions		Optional enable recursion into Material Functions - if true, will also return expressions from inside of MaterialFunctions.
	 *
	 *	@return	bool					true if successful, false if not.
	 */
	UE_API bool GetExpressionsInPropertyChain(EMaterialProperty InProperty,
		TArray<UMaterialExpression*>& OutExpressions, struct FStaticParameterSet* InStaticParameterSet,
		ERHIFeatureLevel::Type InFeatureLevel = ERHIFeatureLevel::Num, EMaterialQualityLevel::Type InQuality = EMaterialQualityLevel::Num, ERHIShadingPath::Type InShadingPath = ERHIShadingPath::Num, const bool bInRecurseIntoMaterialFunctions = false);

	/**
	 *	Recursively retrieve the expressions contained in the chain of the given expression.
	 *
	 *	@param	InExpression						The expression to start at.
	 *	@param	InOutProcessedInputs				A set of processed expression inputs. (To avoid circular loops causing infinite recursion)
	 *	@param	OutExpressions						The set to fill in all of the expressions.
	 *	@param	InStaticParameterSet				Optional static parameter set - if supplied only walk the StaticSwitch branches according to it.
	 *	@Param	InFeatureLevel						Optional feature level - if supplied, only walk FeatureLevelSwitch branches according to it.
	 *	@Param	InQuality							Optional quality switch - if supplied, only walk QualitySwitch branches according to it.
	 *	@Param	InShadingPath						Optional shading path switch - if supplied, only walk ShadingPathSwitch branches according to it.
	 *	@Param	InShaderFrequency					Optional shader frequency - if supplied, only walk ShaderFrequencySwitch branches according to it.
	 *  @Param	bInRecurseIntoMaterialFunctions		Optional enable recursion into Material Functions - if true, will also return expressions from inside of MaterialFunctions.
	 *
	 *	@return	bool					true if successful, false if not.
	 */
	UE_API bool RecursiveGetExpressionChain(UMaterialExpression* InExpression, TSet<FExpressionInput*>& InOutProcessedInputs,
		TSet<UMaterialExpression*>& OutExpressions, struct FStaticParameterSet* InStaticParameterSet,
		ERHIFeatureLevel::Type InFeatureLevel = ERHIFeatureLevel::Num,
		EMaterialQualityLevel::Type InQuality = EMaterialQualityLevel::Num,
		ERHIShadingPath::Type InShadingPath = ERHIShadingPath::Num,
		EShaderFrequency InShaderFrequency = SF_NumFrequencies,
		EMaterialProperty InProperty = MP_MAX,
		const bool bInRecurseIntoMaterialFunctions = false);

	UE_API bool UserRequestsConvertMaterialToSubstrateMaterial();

	enum class EPostEditChangeEffectOnShaders
	{
		Default,
		DoesNotInvalidate
	};

	/**
	 * Handles a property change on the material. With DoesNotInvalidate, a recompile keeps the StateId: for callers whose change
	 * does not alter the shader source, such as an edit to a texture the material references.
	 */
	void PostEditChangePropertyInternal(FPropertyChangedEvent& PropertyChangedEvent, EPostEditChangeEffectOnShaders EffectOnShaders);

	/**
	 * Returns the override that UMaterialStaticSwitchBranchOverrideRegistry applies to a static bool expression of this
	 * material on a shader platform name, or Inherit when none does.
	 */
	UE_API EMaterialStaticSwitchBranchOverride GetStaticSwitchBranchOverride(const UMaterialExpressionStaticBoolParameter* Expression, FName ShaderPlatform) const;

	/**
	 * Sets or clears the override registry's entry for a static bool expression of this material on a shader platform
	 * name, creating the registry asset when needed, and dirties the registry package. The change takes effect the next
	 * time the material caches shaders; call ForceRecompileForRendering inside an FMaterialUpdateContext to apply it right
	 * away. Returns false if nothing changed or no registry is configured.
	 */
	UE_API bool SetStaticSwitchBranchOverride(UMaterialExpressionStaticBoolParameter* Expression, FName ShaderPlatform, EMaterialStaticSwitchBranchOverride Override);

	UE_API bool SetParameterValueEditorOnly(const FName& ParameterName, const FMaterialParameterMetadata& Meta);
	UE_API bool SetVectorParameterValueEditorOnly(FName ParameterName, FLinearColor InValue);
	UE_API bool SetScalarParameterValueEditorOnly(FName ParameterName, float InValue);
	UE_API bool SetTextureParameterValueEditorOnly(FName ParameterName, UTexture* InValue);
	UE_API bool SetTextureCollectionParameterValueEditorOnly(FName ParameterName, UTextureCollection* InValue);
	UE_API bool SetRuntimeVirtualTextureParameterValueEditorOnly(FName ParameterName, URuntimeVirtualTexture* InValue);
	UE_API bool SetSparseVolumeTextureParameterValueEditorOnly(FName ParameterName, USparseVolumeTexture* InValue);
	UE_API bool SetToonProfileParameterValueEditorOnly(FName ParameterName, UToonProfile* InValue);
	UE_API bool SetFontParameterValueEditorOnly(FName ParameterName, UFont* InFontValue, int32 InFontPage);
	UE_API bool SetStaticComponentMaskParameterValueEditorOnly(FName ParameterName, bool R, bool G, bool B, bool A, FGuid OutExpressionGuid);
	UE_API bool SetStaticSwitchParameterValueEditorOnly(FName ParameterName, bool OutValue, FGuid OutExpressionGuid);

	/**
	 * Add an expression node that represents a parameter to the list of material parameters.
	 * @param	Expression	Pointer to the node that is going to be inserted if it's a parameter type.
	 */
	UE_API bool AddExpressionParameter(UMaterialExpression* Expression);

	/**
	 * Removes an expression node that represents a parameter from the list of material parameters.
	 * @param	Expression	Pointer to the node that is going to be removed if it's a parameter type.
	 */
	UE_API bool RemoveExpressionParameter(UMaterialExpression* Expression);

	/**
	 * A parameter with duplicates has to update its peers so that they all have the same value. If this step isn't performed then
	 * the expression nodes will not accurately display the final compiled material.
	 * @param	Parameter	Pointer to the expression node whose state needs to be propagated.
	 */
	UE_API void PropagateExpressionParameterChanges(const UMaterialExpression* Parameter);

	/**
	 * A parameter with duplicates has to update its peers so that they all have the same value. If this step isn't performed then
	 * the expression nodes will not accurately display the final compiled material.
	 * @param	ParameterName	Name of the parameter to update
	 * @param	Meta			New value of the parameter
	 */
	UE_API void PropagateExpressionParameterChanges(const FName& ParameterName, const FMaterialParameterMetadata& Meta);

	/**
	 * Remove the expression from the editor parameters list (if it exists) and then re-adds it.
	 * @param	Expression	The expression node that represents a parameter that needs updating.
	 */
	UE_API void UpdateExpressionParameterName(UMaterialExpression* Expression);

	/**
	 * Iterate through all of the expression nodes in the material and finds any parameters to put in EditorParameters.
	 */
	UE_API void BuildEditorParameterList();

	/**
	 * Return whether the provided expression parameter has duplicates.
	 * @param	Expression	The expression parameter to check for duplicates.
	 */
	UE_API bool HasDuplicateParameters(const UMaterialExpression* Expression);

	/**
	 * Return whether the provided expression dynamic parameter has duplicates.
	 * @param	Expression	The expression dynamic parameter to check for duplicates.
	 */
	UE_API bool HasDuplicateDynamicParameters(const UMaterialExpression* Expression);

	/**
	 * Iterate through all of the expression nodes and fix up changed properties on
	 * matching dynamic parameters when a change occurs.
	 *
	 * @param	Expression	The expression dynamic parameter.
	 */
	UE_API void UpdateExpressionDynamicParameters(const UMaterialExpression* Expression);
#endif // WITH_EDITOR

private:
	/** The owner's FMaterialBuildData, which holds the state these members work on. */
	FMaterialBuildData& GetBuildData();
	const FMaterialBuildData& GetBuildData() const;

#if WITH_EDITOR
	/** Helper function to find an expression by GUID taking into account UMaterialExpressionMaterialFunctionCall. */
	UE_API UMaterialExpression* FindExpressionByGUIDInternal(const FGuid& InGUID, const UClass* ExpectedClass = nullptr);
#endif // WITH_EDITOR
};

#endif // WITH_EDITORONLY_DATA

#undef UE_API
