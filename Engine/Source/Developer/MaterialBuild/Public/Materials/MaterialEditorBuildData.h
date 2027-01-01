// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "Materials/Material.h"
#include "Math/Color.h"
#include "Misc/Guid.h"
#include "Templates/Casts.h"
#include "Templates/Function.h"

#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialEditorOnlyData.h"
#endif

#include "MaterialEditorBuildData.generated.h"

#define UE_API MATERIALBUILD_API

enum class EMaterialTranslateValidationFlags : uint32;
enum EShaderPlatform : uint16;
class UMaterialExpression;
class UMaterialExpressionComment;
class UMaterialExpressionCustomOutput;
class UObject;
class UTexture;
struct FMaterialExpressionCollection;
struct FMaterialInputDescription;
struct FParameterGroupData;
struct FStaticParameterSet;

namespace UE::MaterialBuild
{
#if WITH_EDITORONLY_DATA
	/**
	 * Flip the X coordinates of a material's expressions and space them out more
	 *
	 * @param Expressions   Array of material expressions
	 * @param Comments      Array of material expression comments
	 * @param bScaleCoords  Whether to scale the coordinates to space out nodes
	 * @param Material      The Material to flip its home coords (optional)
	 */
	UE_API void FlipExpressionPositions(TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions, TConstArrayView<TObjectPtr<UMaterialExpressionComment>> Comments, bool bScaleCoords, UMaterial* Material = nullptr);

	/**
	 * Shifts the positions of comments so that they are aligned correctly with other expressions
	 *
	 * @param Comments  Array of comments to fix
	 */
	UE_API void FixCommentPositions(TConstArrayView<TObjectPtr<UMaterialExpressionComment>> Comments);
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	/**
	 * Warns that Owner, a material or material function being loaded, dropped NumDropped expressions because their class
	 * could not be found, naming the missing classes its linker knows.
	 */
	UE_API void LogDroppedMaterialExpressions(const UObject* Owner, int32 NumDropped);
#endif // WITH_EDITOR
}

#if WITH_EDITORONLY_DATA

/**
 * Editor-only UI layout, parameter and tracking data for UMaterial. The legacy inputs are in FMaterialLegacyBuildData. Engine
 * keeps the editor graph in FMaterialGraphData and the members that need Engine in FMaterialBuildEngineData.
 */
UPARTIAL(UMaterial)
struct FMaterialBuildData
{
	GENERATED_BODY()

	FMaterialBuildData()
		: EditorX(0)
		, EditorY(0)
		, EditorPitch(0)
		, EditorYaw(0)
		, bCanMaskedBeAssumedOpaqueWasSet(false)
		, bSavedCachedExpressionData_DEPRECATED(false)
	{
	}

	/** Try to get an existing sorting group with the given name. Nullptr if none is found. */
	UE_API const FParameterGroupData* GetSortingGroup(const FString& InGroupName);

	/** Checks whether a Material is arranged in the old style, with inputs flowing from right to left. */
	bool HasFlippedCoordinates();

	UE_API TConstArrayView<TObjectPtr<UMaterialExpression>> GetExpressions() const;

	/** Includes subgraphs expressions. */
	UE_API TArray<TObjectPtr<UMaterialExpression>> GetAllExpressions() const;

	/* Get all expressions of the requested type */
	template<typename ExpressionType>
	void GetAllExpressionsOfType(TArray<const ExpressionType*>& OutExpressions) const
	{
		for (UMaterialExpression* Expression : GetExpressions())
		{
			ExpressionType* ExpressionPtr = Cast<ExpressionType>(Expression);
			if (ExpressionPtr)
			{
				OutExpressions.Add(ExpressionPtr);
			}
		}
	}

#if WITH_EDITOR
	/**
	 * Visits the expressions of the material, and those of the material functions, layers and blends its expressions use. Stops
	 * early when Predicate returns false, and then returns false.
	 */
	UE_API bool ForEachExpressionInMaterialAndFunctions(TFunctionRef<bool(UMaterialExpression*)> Predicate) const;

	/** Whether ForEachExpressionInMaterialAndFunctions visits an expression of the requested type. */
	template<typename ExpressionType>
	bool HasAnyExpressionsInMaterialAndFunctionsOfType() const
	{
		return !ForEachExpressionInMaterialAndFunctions([](UMaterialExpression* Expression) { return Cast<ExpressionType>(Expression) == nullptr; });
	}

	/** Adds the custom output expressions of the material's own graph, not those in the functions it calls. */
	UE_API void GetAllCustomOutputExpressions(TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs) const;

	UE_API TConstArrayView<TObjectPtr<UMaterialExpressionComment>> GetEditorComments() const;
	UE_API const FMaterialExpressionCollection& GetExpressionCollection() const;
	UE_API FMaterialExpressionCollection& GetExpressionCollection();
	UE_API void AssignExpressionCollection(const FMaterialExpressionCollection& InCollection);

	/**
	*	Get the expression input for the given property
	*
	*	@param	InProperty				The material property chain to inspect, such as MP_BaseColor.
	*
	*	@return	FExpressionInput*		A pointer to the expression input of the property specified,
	*									or NULL if an invalid property was requested (some properties have been removed from UI, those return NULL).
	*/
	UE_API FExpressionInput* GetExpressionInputForProperty(EMaterialProperty InProperty);

	UE_API bool GetExpressionInputDescription(EMaterialProperty InProperty, FMaterialInputDescription& OutDescription);

	/** Get collection of shader tags from this material's expressions. */
	UE_API void GetShaderTags(TArray<FName>& OutShaderTags) const;

	/** Get user flags on the material that influence translation validation errors. */
	UE_API EMaterialTranslateValidationFlags GetMaterialTranslateValidationFlags() const;

	/**
	 * Like IsPropertyActive(), but should be used in context of editor.
	 * For example, there is an optimization that transforms masked materials into opaque materials in certain situations. If this optimization is active,
	 * the opacity mask input will no longer be active normally (since blend mode will be reported as opaque),
	 * but we still want to be able to connect this input from within the material editor.
	 */
	UE_API bool IsPropertyActiveInEditor(EMaterialProperty InProperty) const;

	/** Returns true if this material recompiles on edits to InTexture, and the state of its textures may have changed since its shaders were last cached for rendering. */
	UE_API bool NeedsRecompileForTextureEdit(UTexture const* InTexture) const;

	/**
	 * Sum of the hashes of the texture state that makes the material recompile, over the expressions of the material and of the
	 * functions it calls. Zero when r.Material.TextureStateInShaderMapHash is off.
	 */
	UE_API uint64 GetForceRecompileTextureIdsHash() const;

	/** Recompute the ddc cache key and reload the material in case the key is not the same. It will also make sure lightmass texture reference are up to date. */
	UE_API void UpdateMaterialShaderCacheAndTextureReferences();

	/** Returns true if the override registry forces a static switch parameter of this material dynamic on a shader platform. Safe on any thread. */
	UE_API bool IsStaticSwitchForcedDynamic(FName ParameterName, EShaderPlatform ShaderPlatform) const;

	/**
	 * Removes the static switch parameters the override registry forces dynamic for this material on a shader platform.
	 * Applied only to static parameters that build the shader map id of a MIR translation; MIR translates a switch in the
	 * static parameter set but absent from that id as a dynamic branch.
	 */
	UE_API void RemoveForcedDynamicStaticSwitches(FStaticParameterSet& InOutParameters, EShaderPlatform ShaderPlatform) const;
#endif // WITH_EDITOR

	/** Used to detect duplicate parameters. Does not contain parameters in referenced functions! */
	TMap<FName, TArray<UMaterialExpression*>> EditorParameters;

	UPROPERTY(EditAnywhere, Category = Material, AssetRegistrySearchable)
	FString Description;

	/** These are the shading models present in this material. Note that all these shading models might not be used in all feature levels and quality levels. */
	UPROPERTY(VisibleAnywhere, Transient, Category=Material)
	FString UsedShadingModels;

	UPROPERTY()
	int32 EditorX;

	UPROPERTY()
	int32 EditorY;

	UPROPERTY()
	int32 EditorPitch;

	UPROPERTY()
	int32 EditorYaw;

	/** Whether bCanMaskedBeAssumedOpaque was set when this material was loaded. Drives details panel visibility of that flag only. */
	UPROPERTY(transient)
	uint8 bCanMaskedBeAssumedOpaqueWasSet : 1;

	UPROPERTY()
	bool bSavedCachedExpressionData_DEPRECATED;

	UPROPERTY()
	TArray<FGuid> ReferencedTextureGuids;
};

#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

/**
 * Inputs, expressions and parameter groups of UMaterial saved before they moved to UMaterialEditorOnlyData. PostLoad moves them there. Their types
 * exist only with the editor, so builds without it skip this data when they load an old material.
 */
UPARTIAL(UMaterial)
struct FMaterialLegacyBuildData
{
	GENERATED_BODY()

	FMaterialLegacyBuildData()
	{
		DiffuseColor_DEPRECATED.Constant = FColor(128, 128, 128);
		SpecularColor_DEPRECATED.Constant = FColor(128, 128, 128);
	}

	// WITH_EDITOR implies it. UHT reads it to keep the properties editor-only, so cooking doesn't save them with the material
#if WITH_EDITORONLY_DATA
	UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "GetEditorOnlyData().ParameterGroupData"))
	TArray<FParameterGroupData> ParameterGroupData_DEPRECATED;

	UPROPERTY()
	TArray<TObjectPtr<class UMaterialExpressionComment>> EditorComments_DEPRECATED;

	UPROPERTY()
	TArray<TObjectPtr<class UMaterialExpression>> Expressions_DEPRECATED;

	UPROPERTY()
	FColorMaterialInput DiffuseColor_DEPRECATED;

	UPROPERTY()
	FColorMaterialInput SpecularColor_DEPRECATED;

	UPROPERTY()
	FColorMaterialInput BaseColor_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput Metallic_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput Specular_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput Roughness_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput Anisotropy_DEPRECATED;

	UPROPERTY()
	FVectorMaterialInput Normal_DEPRECATED;

	UPROPERTY()
	FVectorMaterialInput Tangent_DEPRECATED;

	UPROPERTY()
	FColorMaterialInput EmissiveColor_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput Opacity_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput OpacityMask_DEPRECATED;

	UPROPERTY()
	FVectorMaterialInput WorldPositionOffset_DEPRECATED;

	UPROPERTY()
	FColorMaterialInput SubsurfaceColor_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput ClearCoat_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput ClearCoatRoughness_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput AmbientOcclusion_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput Refraction_DEPRECATED;

	UPROPERTY()
	FVector2MaterialInput CustomizedUVs_DEPRECATED[8];

	UPROPERTY()
	FMaterialAttributesInput MaterialAttributes_DEPRECATED;

	UPROPERTY()
	FScalarMaterialInput PixelDepthOffset_DEPRECATED;

	UPROPERTY()
	FShadingModelMaterialInput ShadingModelFromMaterialExpression_DEPRECATED;

	UPROPERTY()
	FSubstrateMaterialInput FrontMaterial_DEPRECATED;
#endif // WITH_EDITORONLY_DATA
};

#endif // WITH_EDITOR

#undef UE_API
