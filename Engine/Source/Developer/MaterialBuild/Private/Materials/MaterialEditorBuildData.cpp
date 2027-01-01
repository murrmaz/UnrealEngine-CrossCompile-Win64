// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialEditorBuildData.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Texture.h"
#include "HAL/IConsoleManager.h"
#include "MaterialAsyncCacheTracker.h"
#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/IMaterialHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionComment.h"
#include "Materials/MaterialExpressionCustomOutput.h"
#include "Materials/MaterialFunctionInterface.h"
#include "RenderAssetsLogs.h"
#include "UObject/LinkerLoad.h"

#if WITH_EDITOR
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunctionInterfaceUtils.h"
#include "Materials/MaterialStaticSwitchBranchOverrideRegistry.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialEditorBuildData)

#if WITH_EDITOR
static bool GTextureStateInShaderMapHash = true;
static FAutoConsoleVariableRef CVarTextureStateInShaderMapHash(
	TEXT("r.Material.TextureStateInShaderMapHash"),
	GTextureStateInShaderMapHash,
	TEXT("When enabled, compile-relevant texture state contributes to material shadermap DDC keys.\n")
	TEXT("Modifying this invalidates all material shadermaps."),
	ECVF_ReadOnly);
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
TConstArrayView<TObjectPtr<UMaterialExpression>> FMaterialBuildData::GetExpressions() const
{
	return GetOwner().GetEditorOnlyData()->ExpressionCollection.Expressions;
}

TArray<TObjectPtr<UMaterialExpression>> FMaterialBuildData::GetAllExpressions() const
{
	const UMaterial& Owner = GetOwner();
	TArray<TObjectPtr<UMaterialExpression>> Expressions;
	Expressions.Append(Owner.GetEditorOnlyData()->ExpressionCollection.Expressions);

	for (const FMaterialFunctionInfo& FunctionInfo : Owner.GetCachedExpressionData().FunctionInfos)
	{
		if (!FunctionInfo.Function)
		{
			continue;
		}

		Expressions.Append(FunctionInfo.Function->GetExpressions());
	}

	return Expressions;
}

#if WITH_EDITOR
static bool ForEachExpressionInFunction(UMaterialFunctionInterface* MaterialFunction, TFunctionRef<bool(UMaterialExpression*)> Predicate)
{
	if (MaterialFunction)
	{
		for (UMaterialFunctionInterface* Function : UE::MaterialBuild::GetDependenciesAndBaseFunction(*MaterialFunction))
		{
			for (UMaterialExpression* FunctionExpression : Function->GetExpressions())
			{
				if (!Predicate(FunctionExpression))
				{
					return false;
				}
			}
		}
	}
	return true;
}

bool FMaterialBuildData::ForEachExpressionInMaterialAndFunctions(TFunctionRef<bool(UMaterialExpression*)> Predicate) const
{
	for (UMaterialExpression* Expression : GetExpressions())
	{
		if (!Predicate(Expression))
		{
			return false;
		}

		if (const UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
		{
			if (!ForEachExpressionInFunction(FunctionCall->MaterialFunction, Predicate))
			{
				return false;
			}
		}
		else if (const UMaterialExpressionMaterialAttributeLayers* LayersExpression = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression))
		{
			for (UMaterialFunctionInterface* Layer : LayersExpression->GetLayers())
			{
				if (!ForEachExpressionInFunction(Layer, Predicate))
				{
					return false;
				}
			}

			for (UMaterialFunctionInterface* Blend : LayersExpression->GetBlends())
			{
				if (!ForEachExpressionInFunction(Blend, Predicate))
				{
					return false;
				}
			}
		}
	}
	return true;
}

void FMaterialBuildData::GetAllCustomOutputExpressions(TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs) const
{
	for (UMaterialExpression* Expression : GetExpressions())
	{
		if (UMaterialExpressionCustomOutput* CustomOutput = Cast<UMaterialExpressionCustomOutput>(Expression))
		{
			OutCustomOutputs.Add(CustomOutput);
		}
	}
}
#endif // WITH_EDITOR

const FParameterGroupData* FMaterialBuildData::GetSortingGroup(const FString& InGroupName)
{
#if WITH_EDITOR
	UMaterialEditorOnlyData* LocalData = GetOwner().GetEditorOnlyData();
	if (LocalData)
	{
		return LocalData->ParameterGroupData.FindByKey(InGroupName);
	}
#endif
	return nullptr;
}

bool FMaterialBuildData::HasFlippedCoordinates()
{
	uint32 ReversedInputCount = 0;
	uint32 StandardInputCount = 0;

	const int32 MaterialEditorX = EditorX;
	// Check inputs to see if they are right of the root node
	for (int32 InputIndex = 0; InputIndex < MP_MAX; InputIndex++)
	{
		FExpressionInput* Input = GetExpressionInputForProperty((EMaterialProperty)InputIndex);
		if (Input && Input->Expression)
		{
			if (Input->Expression->MaterialExpressionEditorX > MaterialEditorX)
			{
				++ReversedInputCount;
			}
			else
			{
				++StandardInputCount;
			}
		}
	}

	// Can't be sure coords are flipped if most are set out correctly
	return ReversedInputCount > StandardInputCount;
}

void UE::MaterialBuild::FlipExpressionPositions(TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions, TConstArrayView<TObjectPtr<UMaterialExpressionComment>> Comments, bool bScaleCoords, UMaterial* InMaterial)
{
	// Rough estimate of average increase in node size for the new editor
	const float PosScaling = bScaleCoords ? 1.25f : 1.0f;

	if (InMaterial)
	{
		int32& MaterialEditorX = InMaterial->GetPartial<FMaterialBuildData>().EditorX;
		MaterialEditorX = -MaterialEditorX;
	}
	for (int32 ExpressionIndex = 0; ExpressionIndex < Expressions.Num(); ExpressionIndex++)
	{
		UMaterialExpression* Expression = Expressions[ExpressionIndex];
		if (Expression)
		{
			Expression->MaterialExpressionEditorX = -Expression->MaterialExpressionEditorX * PosScaling;
			Expression->MaterialExpressionEditorY *= PosScaling;
		}
	}
	for (int32 ExpressionIndex = 0; ExpressionIndex < Comments.Num(); ExpressionIndex++)
	{
		UMaterialExpressionComment* Comment = Comments[ExpressionIndex];
		if (Comment)
		{
			Comment->MaterialExpressionEditorX = (-Comment->MaterialExpressionEditorX - Comment->SizeX) * PosScaling;
			Comment->MaterialExpressionEditorY *= PosScaling;
			Comment->SizeX *= PosScaling;
			Comment->SizeY *= PosScaling;
		}
	}
}

void UE::MaterialBuild::FixCommentPositions(TConstArrayView<TObjectPtr<UMaterialExpressionComment>> Comments)
{
	// equivalent to 1/1.25 * 0.25 to get the amount that should have been used when first flipping
	const float SizeScaling = 0.2f;

	for (int32 Index = 0; Index < Comments.Num(); Index++)
	{
		UMaterialExpressionComment* Comment = Comments[Index];
		Comment->MaterialExpressionEditorX -= Comment->SizeX * SizeScaling;
	}
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
// Expressions whose class can't be found load as null and get silently removed, so report them.
void UE::MaterialBuild::LogDroppedMaterialExpressions(const UObject* Owner, int32 NumDropped)
{
	// The linker only warns about missing classes for public exports, so recover the class names from its export map.
	TArray<FString> ClassNames;
	if (const FLinkerLoad* Linker = Owner->GetLinker())
	{
		for (const FObjectExport& Export : Linker->ExportMap)
		{
			// bExportLoadFailed also covers other failures (outer, template, ...), so require an unresolved class import.
			const bool bClassMissing = Export.ClassIndex.IsImport() && !Linker->Imp(Export.ClassIndex).XObject;
			if (Export.bExportLoadFailed && bClassMissing && Export.OuterIndex.IsExport() && Linker->Exp(Export.OuterIndex).Object == Owner)
			{
				ClassNames.AddUnique(Linker->GetClassName(Export.ThisIndex).ToString());
			}
		}
	}

	UE_LOGF(LogMaterial, Warning, "%ls dropped %d expression(s) on load because their class could not be found%ls. "
		"Any connections through them are lost and the material may fail to compile. Recreate the missing nodes and resave the asset.",
		*Owner->GetFullName(), NumDropped,
		ClassNames.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" (%s)"), *FString::Join(ClassNames, TEXT(", "))));
}

TConstArrayView<TObjectPtr<UMaterialExpressionComment>> FMaterialBuildData::GetEditorComments() const
{
	return GetOwner().GetEditorOnlyData()->ExpressionCollection.EditorComments;
}

const FMaterialExpressionCollection& FMaterialBuildData::GetExpressionCollection() const
{
	return GetOwner().GetEditorOnlyData()->ExpressionCollection;
}

FMaterialExpressionCollection& FMaterialBuildData::GetExpressionCollection()
{
	return GetOwner().GetEditorOnlyData()->ExpressionCollection;
}

void FMaterialBuildData::AssignExpressionCollection(const FMaterialExpressionCollection& InCollection)
{
	GetOwner().GetEditorOnlyData()->ExpressionCollection = InCollection;
}

static bool ContainsForceDynamicOverride(TConstArrayView<FMaterialStaticSwitchBranchOverride> Overrides, FName ParameterName, FName ShaderPlatformName)
{
	return Overrides.ContainsByPredicate(
		[ParameterName, ShaderPlatformName](const FMaterialStaticSwitchBranchOverride& Entry)
		{
			return Entry.Override == EMaterialStaticSwitchBranchOverride::ForceDynamic && Entry.AppliesTo(ParameterName, ShaderPlatformName);
		});
}

bool FMaterialBuildData::IsStaticSwitchForcedDynamic(FName ParameterName, EShaderPlatform ShaderPlatform) const
{
	const FName ShaderPlatformName = FDataDrivenShaderPlatformInfo::GetName(ShaderPlatform);
	bool bForcedDynamic = false;
	UMaterialStaticSwitchBranchOverrideRegistry::ReadOverrides(GetOwner(),
		[ParameterName, ShaderPlatformName, &bForcedDynamic](TConstArrayView<FMaterialStaticSwitchBranchOverride> Overrides)
		{
			bForcedDynamic = ContainsForceDynamicOverride(Overrides, ParameterName, ShaderPlatformName);
		});
	return bForcedDynamic;
}

void FMaterialBuildData::RemoveForcedDynamicStaticSwitches(FStaticParameterSet& InOutParameters, EShaderPlatform ShaderPlatform) const
{
	const FName ShaderPlatformName = FDataDrivenShaderPlatformInfo::GetName(ShaderPlatform);
	UMaterialStaticSwitchBranchOverrideRegistry::ReadOverrides(GetOwner(),
		[&InOutParameters, ShaderPlatformName](TConstArrayView<FMaterialStaticSwitchBranchOverride> Overrides)
		{
			if (Overrides.IsEmpty())
			{
				return;
			}
			InOutParameters.StaticSwitchParameters.RemoveAll(
				[Overrides, ShaderPlatformName](const FStaticSwitchParameter& Parameter)
				{
					return ContainsForceDynamicOverride(Overrides, Parameter.ParameterInfo.Name, ShaderPlatformName);
				});
		});
}

void FMaterialBuildData::GetShaderTags(TArray<FName>& OutShaderTags) const
{
	const UMaterial& Owner = GetOwner();
	if (!Owner.CachedExpressionData || !Owner.CachedExpressionData->EditorOnlyData)
	{
		return;
	}

	OutShaderTags.Append(Owner.CachedExpressionData->EditorOnlyData->ShaderTags);
}

EMaterialTranslateValidationFlags FMaterialBuildData::GetMaterialTranslateValidationFlags() const
{
	const UMaterial& Owner = GetOwner();
	EMaterialTranslateValidationFlags Flags = EMaterialTranslateValidationFlags::None;
	if (!Owner.bRelaxRuntimeVirtualTextureRestrictions && !Owner.bRelaxRuntimeVirtualTextureRestrictionsForOldContent)
	{
		Flags |= EMaterialTranslateValidationFlags::Strict_RuntimeVirtualTexture;
	}
	return Flags;
}

bool FMaterialBuildData::NeedsRecompileForTextureEdit(UTexture const* InTexture) const
{
	const UMaterial& Owner = GetOwner();
	// A real hash that happens to equal MAX_uint64 is treated as unset, which only costs a redundant recompile
	const bool bCompareHash = GTextureStateInShaderMapHash && Owner.CachedForceRecompileTextureIdsHash != MAX_uint64;

	// Single walk that both finds InTexture and accumulates the same hash as GetForceRecompileTextureIdsHash
	bool bReferencesTexture = false;
	uint64 ForceRecompileTexturesHash = 0;
	TArray<UTexture*> ExpressionForceRecompileTextures;
	const TArray<TObjectPtr<UMaterialExpression>> Expressions = GetAllExpressions();
	for (const UMaterialExpression* MaterialExpression : Expressions)
	{
		if (!MaterialExpression)
		{
			continue;
		}

		if (!bReferencesTexture)
		{
			ExpressionForceRecompileTextures.Reset();
			MaterialExpression->GetTexturesForceMaterialRecompile(ExpressionForceRecompileTextures);
			bReferencesTexture = ExpressionForceRecompileTextures.Contains(InTexture);
			if (bReferencesTexture && !bCompareHash)
			{
				return true;
			}
		}

		if (bCompareHash)
		{
			ForceRecompileTexturesHash += MaterialExpression->GetTexturesForceMaterialRecompileHash();
		}
	}

	return bReferencesTexture && ForceRecompileTexturesHash != Owner.CachedForceRecompileTextureIdsHash;
}

uint64 FMaterialBuildData::GetForceRecompileTextureIdsHash() const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::GetForceRecompileTextureIdsHash);
	if (!GTextureStateInShaderMapHash)
	{
		return 0;
	}

	uint64 ForceRecompileTexturesHash = 0;
	const TArray<TObjectPtr<UMaterialExpression>> Expressions = GetAllExpressions();
	for (const UMaterialExpression* MaterialExpression : Expressions)
	{
		if (!MaterialExpression)
		{
			continue;
		}

		const uint64 ExpressionForceRecompileTextureHashes = MaterialExpression->GetTexturesForceMaterialRecompileHash();
		ForceRecompileTexturesHash += ExpressionForceRecompileTextureHashes;
	}

	return ForceRecompileTexturesHash;
}

void FMaterialBuildData::UpdateMaterialShaderCacheAndTextureReferences()
{
	UMaterial& Owner = GetOwner();

	// The pending caches of the instances of the material were begun under the state id replaced below.
	FMaterialAsyncCacheTracker::Get().CancelForEdit(Owner);

	//Cancel any current compilation jobs that are in flight for this material.
	Owner.CancelOutstandingCompilation();

	//Force a recompute of the DDC key
	Owner.CacheResourceShadersForRendering(true);

	// Ensure that the ReferencedTextureGuids array is up to date.
	if (GIsEditor)
	{
		Owner.UpdateLightmassTextureTracking();
	}

	// Ensure that any components with static elements using this material have their render state recreated
	// so changes are propagated to them. The preview material is only applied to the preview mesh component,
	// and that reregister is handled by the material editor.
	if (!Owner.bIsPreviewMaterial && !Owner.bIsFunctionPreviewMaterial && !Owner.bIsMaterialEditorStatsMaterial)
	{
		UE::Materials::GetMaterialHost().OnAllMaterialRenderStateInvalidated();
	}
	// needed for UMaterial as it doesn't have the InitResources() override where this is called
	Owner.PropagateDataToMaterialProxy();
}

FExpressionInput* FMaterialBuildData::GetExpressionInputForProperty(EMaterialProperty InProperty)
{
	return GetOwner().GetEditorOnlyData()->GetExpressionInputForProperty(InProperty);
}

static void SetMaterialInputDescription(FColorMaterialInput& Input, bool bHidden, FMaterialInputDescription& OutDescription)
{
	OutDescription.Type = UE::Shader::EValueType::Float3;
	OutDescription.Input = &Input;
	OutDescription.bUseConstant = Input.UseConstant;
	OutDescription.bHidden = bHidden;
	const FLinearColor ConstantColor(Input.Constant);
	OutDescription.ConstantValue = UE::Shader::FValue(ConstantColor.R, ConstantColor.G, ConstantColor.B);
}

static void SetMaterialInputDescription(FVectorMaterialInput& Input, bool bHidden, FMaterialInputDescription& OutDescription)
{
	OutDescription.Type = UE::Shader::EValueType::Float3;
	OutDescription.Input = &Input;
	OutDescription.bUseConstant = Input.UseConstant;
	OutDescription.bHidden = bHidden;
	OutDescription.ConstantValue = Input.Constant;
}

static void SetMaterialInputDescription(FVector2MaterialInput& Input, bool bHidden, FMaterialInputDescription& OutDescription)
{
	OutDescription.Type = UE::Shader::EValueType::Float2;
	OutDescription.Input = &Input;
	OutDescription.bUseConstant = Input.UseConstant;
	OutDescription.bHidden = bHidden;
	OutDescription.ConstantValue = Input.Constant;
}

static void SetMaterialInputDescription(FScalarMaterialInput& Input, bool bHidden, FMaterialInputDescription& OutDescription)
{
	OutDescription.Type = UE::Shader::EValueType::Float1;
	OutDescription.Input = &Input;
	OutDescription.bUseConstant = Input.UseConstant;
	OutDescription.bHidden = bHidden;
	OutDescription.ConstantValue = Input.Constant;
}

static void SetMaterialInputDescription(FShadingModelMaterialInput& Input, bool bHidden, FMaterialInputDescription& OutDescription)
{
	OutDescription.Type = UE::Shader::EValueType::Int1;
	OutDescription.Input = &Input;
	OutDescription.bUseConstant = false;
	OutDescription.bHidden = bHidden;
}

static void SetMaterialInputDescription(FMaterialAttributesInput& Input, bool bHidden, FMaterialInputDescription& OutDescription)
{
	OutDescription.Type = UE::Shader::EValueType::Struct;
	OutDescription.Input = &Input;
	OutDescription.bUseConstant = false;
	OutDescription.bHidden = bHidden;
}

static void SetMaterialInputDescription(FSubstrateMaterialInput& Input, bool bHidden, FMaterialInputDescription& OutDescription)
{
	OutDescription.Type = UE::Shader::EValueType::Struct;
	OutDescription.Input = &Input;
	OutDescription.bUseConstant = false;
	OutDescription.bHidden = bHidden;
}

// Maps the same properties as UMaterialEditorOnlyData::GetExpressionInputForProperty; a new material input goes in both.
bool FMaterialBuildData::GetExpressionInputDescription(EMaterialProperty InProperty, FMaterialInputDescription& OutDescription)
{
	UMaterialEditorOnlyData* EditorOnly = GetOwner().GetEditorOnlyData();
	switch (InProperty)
	{
	case MP_EmissiveColor: SetMaterialInputDescription(EditorOnly->EmissiveColor, false, OutDescription); return true;
	case MP_Opacity: SetMaterialInputDescription(EditorOnly->Opacity, false, OutDescription); return true;
	case MP_OpacityMask: SetMaterialInputDescription(EditorOnly->OpacityMask, false, OutDescription); return true;
	case MP_BaseColor: SetMaterialInputDescription(EditorOnly->BaseColor, false, OutDescription); return true;
	case MP_Metallic: SetMaterialInputDescription(EditorOnly->Metallic, false, OutDescription); return true;
	case MP_Specular: SetMaterialInputDescription(EditorOnly->Specular, false, OutDescription); return true;
	case MP_Roughness: SetMaterialInputDescription(EditorOnly->Roughness, false, OutDescription); return true;
	case MP_Anisotropy: SetMaterialInputDescription(EditorOnly->Anisotropy, false, OutDescription); return true;
	case MP_Normal: SetMaterialInputDescription(EditorOnly->Normal, false, OutDescription); return true;
	case MP_Tangent: SetMaterialInputDescription(EditorOnly->Tangent, false, OutDescription); return true;
	case MP_WorldPositionOffset: SetMaterialInputDescription(EditorOnly->WorldPositionOffset, false, OutDescription); return true;
	case MP_Displacement: SetMaterialInputDescription(EditorOnly->Displacement, false, OutDescription); return true;
	case MP_SubsurfaceColor: SetMaterialInputDescription(EditorOnly->SubsurfaceColor, false, OutDescription); return true;
	case MP_CustomData0: SetMaterialInputDescription(EditorOnly->ClearCoat, false, OutDescription); return true;
	case MP_CustomData1: SetMaterialInputDescription(EditorOnly->ClearCoatRoughness, false, OutDescription); return true;
	case MP_AmbientOcclusion: SetMaterialInputDescription(EditorOnly->AmbientOcclusion, false, OutDescription); return true;
	case MP_Refraction: SetMaterialInputDescription(EditorOnly->Refraction, false, OutDescription); return true;
	case MP_MaterialAttributes: SetMaterialInputDescription(EditorOnly->MaterialAttributes, false, OutDescription); return true;
	case MP_PixelDepthOffset: SetMaterialInputDescription(EditorOnly->PixelDepthOffset, false, OutDescription); return true;
	case MP_ShadingModel: SetMaterialInputDescription(EditorOnly->ShadingModelFromMaterialExpression, false, OutDescription); return true;
	case MP_SurfaceThickness: SetMaterialInputDescription(EditorOnly->SurfaceThickness, false, OutDescription); return true;
	case MP_FrontMaterial: SetMaterialInputDescription(EditorOnly->FrontMaterial, false, OutDescription); return true;
	default:
		if (InProperty >= MP_CustomizedUVs0 && InProperty <= MP_CustomizedUVs7)
		{
			SetMaterialInputDescription(EditorOnly->CustomizedUVs[InProperty - MP_CustomizedUVs0], false, OutDescription);
			return true;
		}
		return false;
	}
}

bool FMaterialBuildData::IsPropertyActiveInEditor(EMaterialProperty InProperty) const
{
	const UMaterial& Owner = GetOwner();
	// explicitly DON'T use getters for BlendMode/ShadingModel...these getters may return an optimized value
	// we want the actual value that's been set by the user in the material editor
	return UMaterial::IsPropertyActiveInternal(InProperty,
		Owner.MaterialDomain,
		Owner.BlendMode,
		Owner.ShadingModels,
		Owner.TranslucencyLightingMode,
		Owner.RefractionMethod,
		Owner.IsTessellationEnabled(),
		Owner.IsPostProcessMaterialOutputingAlpha(),
		Owner.bUsesDistortion,
		Owner.IsShadingModelFromMaterialExpression(),
		Owner.IsTranslucencyWritingVelocity(),
		Owner.IsThinSurface(),
		Owner.IsPropertySupported(InProperty),
		Owner.GetEditorOnlyData()->FrontMaterial.IsConnected());
}
#endif // WITH_EDITOR
