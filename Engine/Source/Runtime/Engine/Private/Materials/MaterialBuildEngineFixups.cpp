// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialBuildEngineFixups.h"

#include "Editor/IEditorMiscProvider.h"
#include "EditorFramework/ThumbnailInfo.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialShaderType.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialEngineData.h"
#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceEngineData.h"
#include "Materials/MaterialInstanceUpdateParameterSet.h"
#include "Materials/MaterialInterfaceBuildData.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "RenderUtils.h"
#include "UObject/FortniteMainBranchObjectVersion.h"

#if WITH_EDITOR
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialBuildLoadFixups.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionClearCoatNormalCustomOutput.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCustomOutput.h"
#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSampleParameter.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionShadingModel.h"
#include "Materials/MaterialExpressionSingleLayerWaterMaterialOutput.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionStaticComponentMaskParameter.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionTangentOutput.h"
#include "Materials/MaterialExpressionTextureCollectionParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#include "Materials/MaterialExpressionThinTranslucentMaterialOutput.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialInterfaceEditorOnlyData.h"
#endif

// Defined in MaterialExpressions.cpp.
bool IsPreviewUnlitMaterial(const UMaterial* InMaterial);

namespace UE::Materials::Private
{

#if WITH_EDITOR

static FSubstrateMaterialInfo GetSubstrateMaterialInfo(UMaterialEditorOnlyData* EditorOnly)
{
	FSubstrateMaterialInfo Out;
	if (Substrate::IsSubstrateEnabled() && EditorOnly->FrontMaterial.IsConnected())
	{
		check(EditorOnly->FrontMaterial.Expression);
		if (EditorOnly->FrontMaterial.Expression->IsResultSubstrateMaterial(EditorOnly->FrontMaterial.OutputIndex, {}))
		{
			EditorOnly->FrontMaterial.Expression->GatherSubstrateMaterialInfo(Out, EditorOnly->FrontMaterial.OutputIndex);
		}
	}
	return Out;
}

static void UpdatePropertyConnectedMask(const FSubstrateMaterialInfo& InSubstrateMaterialInfo, FMaterialCachedExpressionData* Out)
{
	if (Substrate::IsSubstrateEnabled() && (InSubstrateMaterialInfo.IsValid() || InSubstrateMaterialInfo.HasShadingModelFromExpression()) && Out)
	{
		// Mask of all input collected by Substrate BSDF nodes
		static const uint64 ConnectionMask =
			  (1ull << MP_BaseColor)
			| (1ull << MP_Metallic)
			| (1ull << MP_Specular)
			| (1ull << MP_Roughness)
			| (1ull << MP_Anisotropy)
			| (1ull << MP_EmissiveColor)
			| (1ull << MP_Normal)
			| (1ull << MP_Tangent)
			| (1ull << MP_SubsurfaceColor)
			| (1ull << MP_CustomData0)
			| (1ull << MP_CustomData1)
			| (1ull << MP_Opacity)
			| (1ull << MP_ShadingModel)
			| (1ull << MP_DiffuseColor)
			| (1ull << MP_SpecularColor);

		// Override the cached expression data with collected connection from InSubstrateMaterialInfo, but preserve all other input (e.g., refraction)
		Out->PropertyConnectedMask &= ~ConnectionMask;
		Out->PropertyConnectedMask |= InSubstrateMaterialInfo.GetPropertyConnected();
	}
}

static void AddSurfaceSubstrateShadingModelFromMaterialShadingModels(FSubstrateMaterialInfo& OutInfo, const FMaterialShadingModelField& InShadingModels)
{
	if (InShadingModels.HasShadingModel(MSM_Unlit))				{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_Unlit); }
	if (InShadingModels.HasShadingModel(MSM_DefaultLit))		{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_DefaultLit); }
	if (InShadingModels.HasShadingModel(MSM_Subsurface))		{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceWrap); }
	if (InShadingModels.HasShadingModel(MSM_PreintegratedSkin))	{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceMFP); }
	if (InShadingModels.HasShadingModel(MSM_ClearCoat))			{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_ClearCoat); }
	if (InShadingModels.HasShadingModel(MSM_SubsurfaceProfile))	{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceProfile); }
	if (InShadingModels.HasShadingModel(MSM_TwoSidedFoliage))	{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceThinTwoSided); }
	if (InShadingModels.HasShadingModel(MSM_Hair))				{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_Hair); }
	if (InShadingModels.HasShadingModel(MSM_Cloth))				{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_Cloth); }
	if (InShadingModels.HasShadingModel(MSM_Eye))				{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_Eye); }
	if (InShadingModels.HasShadingModel(MSM_SingleLayerWater))	{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_SingleLayerWater); }
	if (InShadingModels.HasShadingModel(MSM_ThinTranslucent))	{ OutInfo.AddShadingModel(ESubstrateShadingModel::SSM_ThinTranslucent); }
}

static void AddSurfaceSubstrateShadingModelFromMaterialShadingModel(FSubstrateMaterialInfo& OutInfo, const EMaterialShadingModel& InShadingModel)
{
	if (InShadingModel < MSM_NUM)
	{
		FMaterialShadingModelField ShadingModel;
		ShadingModel.AddShadingModel(InShadingModel);
		AddSurfaceSubstrateShadingModelFromMaterialShadingModels(OutInfo, ShadingModel);
	}
}

#define SUBSTRATE_MOVE_CONNECTION 0
#define SUBSTRATE_COPY_CONNECTION 1

// Current conversion version - This means that the material has run FMaterialBuildEngineFixups::ConvertToSubstrate() once, 
// and its data has been converted.
static int32 GetSubstrateConversionVersion()	{ return  1; }
// Default version - This means that:
//  * The material has run FMaterialBuildEngineFixups::ConvertToSubstrate() once, but no conversion was needed 
//  * Or that the material has been updated/touched since its conversion (e.g., manual edit)
// In both case, there is no longer needs to rerun FMaterialBuildEngineFixups::ConvertToSubstrate()
static int32 GetSubstrateNoConversionVersion()	{ return  0; }
// Substrate version
// 0: Glint conversion
static int32 GetSubstrateVersion()				{ return 0; }

static void ConvertSlabExpressionMaterialSubSurfaceType(TConstArrayView<TObjectPtr<UMaterialExpression>> InExpressions, EBlendMode InBlendMode, bool bInIsThinSurface)
{
	for (UMaterialExpression* Expression : InExpressions)
	{
		if (UMaterialExpressionSubstrateSlabBSDF* SlabExpression = Cast<UMaterialExpressionSubstrateSlabBSDF>(Expression))
		{
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			if (!IsOpaqueBlendMode(InBlendMode))
			{
				SlabExpression->SubSurfaceType = EMaterialSubSurfaceType::MSS_SimpleVolume;
			}
			else if (SlabExpression->bUseSSSDiffusion)
			{
				SlabExpression->SubSurfaceType = EMaterialSubSurfaceType::MSS_Diffusion;
			}
			else if (bInIsThinSurface)
			{
				SlabExpression->SubSurfaceType = EMaterialSubSurfaceType::MSS_TwoSidedWrap;
			}
			else
			{
				SlabExpression->SubSurfaceType = EMaterialSubSurfaceType::MSS_Wrap;
			}
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
		}
		else if (UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
		{
			if (FunctionCall->MaterialFunction)
			{
				ConvertSlabExpressionMaterialSubSurfaceType(FunctionCall->MaterialFunction->GetExpressions(), InBlendMode, bInIsThinSurface);
			}
		}
	}
}

static void ConvertSlabExpressionGlintDensity(UMaterial* InMaterial)
{
	// Convert existing Substrate material with glint. 
	// The FrontMaterial is expected to be connected. We rely on the Substrate version to make different 
	// between material already converted and not (in addition to the global object version which now insure all new material will have the 
	// correct glint density parameterization)
	UMaterialEditorOnlyData* EditorOnly = InMaterial->GetEditorOnlyData();
	if (EditorOnly && EditorOnly->SubstrateVersion < 0 && EditorOnly->FrontMaterial.IsConnected())
	{
		TArray<UMaterialExpressionSubstrateSlabBSDF*> SlabExpressions;
		InMaterial->GetPartial<FMaterialBuildEngineData>().GetAllExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSubstrateSlabBSDF>(SlabExpressions);
		for (UMaterialExpressionSubstrateSlabBSDF* SlabExpression : SlabExpressions)
		{
			if (SlabExpression->GlintValue.IsConnected())
			{
				// Gather custom output for thin translucency
				// Empty material: Create by default a slab node
				UMaterialFunction* ConversionMF = LoadObject<UMaterialFunction>(nullptr, TEXT("/Engine/Functions/Substrate/SMF_GlintConversion.SMF_GlintConversion"));
				if (ConversionMF)
				{
					ConversionMF->UpdateFromFunctionResource();
					ConversionMF->PostEditChange();
					ConversionMF->ConditionalPostLoad();

					UMaterialExpressionMaterialFunctionCall* MFCallNode = NewObject<UMaterialExpressionMaterialFunctionCall>(InMaterial);
					if (MFCallNode->SetMaterialFunction(ConversionMF))
					{
						// This is needed for input/output expressions to be set correctly, otherwise compilation will fail.
						EditorOnly->ExpressionCollection.AddExpression(MFCallNode);
						MFCallNode->MaterialExpressionEditorX = SlabExpression->MaterialExpressionEditorX - 200;
						MFCallNode->MaterialExpressionEditorY = SlabExpression->MaterialExpressionEditorY + 500;

						// Connect GlintValue graph to the MF input
						if (SlabExpression->GlintValue.IsConnected())
						{
							MFCallNode->GetInput(0/*Density*/)->Connect(SlabExpression->GlintValue.OutputIndex, SlabExpression->GlintValue.Expression);
							SlabExpression->GlintValue.Expression = nullptr;
						}

						// Connect the MF output to the GlintValue input
						SlabExpression->GlintValue.Connect(0, MFCallNode);

						MFCallNode->UpdateFromFunctionResource();
						MFCallNode->PostEditChange();
						MFCallNode->ConditionalPostLoad();
					}
				}
			}
		}

		// Update substrate version
		// Even if no glint conversion was done, we save the new Substrate's version (from -1 to 0)
		EditorOnly->SubstrateVersion = GetSubstrateVersion();
	}
}

bool FMaterialBuildEngineFixups::IsMaterialAlreadyConvertedToSubstrate(const UMaterial* InMaterial, const UMaterialEditorOnlyData* InEditorOnly)
{
	return
		InEditorOnly->FrontMaterial.IsConnected() ||
		InMaterial->GetPartial<FMaterialBuildEngineData>().HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSubstrateBSDF>();
}

bool FMaterialBuildEngineFixups::ShouldAllowSubstrateReset(const UMaterialEditorOnlyData* EditorOnly)
{
	// We do reset the conversion to as "has been run" when Substrate is authored using the root node instead of FrontMaterial.
	return !Substrate::IsHiddenMaterialAssetConversionEnabled() || (EditorOnly && EditorOnly->FrontMaterial.IsConnected());
}

void FMaterialBuildEngineFixups::ConvertLegacySubstrateSlabs(UMaterial& Material, int32 FortMainVer)
{
	// Convert UMaterialExpressionSubstrateSlabBSDF::bUseSSSDiffution into UMaterialExpressionSubstrateSlabBSDF::SubSurfaceType
	if (FortMainVer < FFortniteMainBranchObjectVersion::AddMaterialSubstrateSubsurfaceType)
	{
		ConvertSlabExpressionMaterialSubSurfaceType(Material.GetPartial<FMaterialBuildData>().GetExpressions(), Material.BlendMode, Material.bIsThinSurface);
	}

	if (FortMainVer < FFortniteMainBranchObjectVersion::ConvertGlintDensity)
	{
		ConvertSlabExpressionGlintDensity(&Material);
	}
}

bool FMaterialBuildEngineFixups::ConvertToSubstrate(UMaterial& Material, bool bAllowEmptyMaterialUpdate, bool bRequestedByUser)
{
	/*
	* The data flow for legacy material conversion node that can be used in isolation is as such:
	*
	* --- Conversion time - FMaterialBuildEngineFixups::ConvertToSubstrate()
	*     Shading model => legacy node setup (shading model from expression? relink input : otherwise set the shading model on the conversion node itself)
	*
	* --- GatherSubstrateMaterialInfo
	*     Send back what is the shading model used, or if it is "from expression"
	*
	* --- UMaterial::RebuildShadingModelField()
	*     Set material Domain, ShadingModel and ShadingModels according to the returned value from GatherSubstrateMaterialInfo gathered from the graph.
	*     Those values are not authorable but do enable shading models via defines from the HLSLTranslator. Seeing them being correct also helps to understand and debug.
	*
	* --- Material instance shading model override
	*     Overridden from the HLSLTranslator when detected by comparing base and instanced materials.
	*/
	if (!Substrate::IsSubstrateEnabled())
	{
		return false;
	}

	UMaterialEditorOnlyData* EditorOnly = Material.GetEditorOnlyData();

	// * If the current material has already been converted & versioned, skip the conversion. 
	// * Store the current version of Substrate's auto-conversion
	//   This allows to version the conversion, and safely update auto-converted materials if they have been saved.
	// * If no conversion was needed, the conversion version is set to 0, to avoid rerunning this function
	if ((EditorOnly->SubstrateConversionVersion == GetSubstrateConversionVersion() || EditorOnly->SubstrateConversionVersion == GetSubstrateNoConversionVersion()) && EditorOnly->SubstrateVersion == GetSubstrateVersion() && !bRequestedByUser)
	{
		return false;
	}
	else if (bRequestedByUser && EditorOnly->FrontMaterial.IsConnected())
	{
		RebuildShadingModelField(Material);
		return false; // We do not convert if the front material pin has is already connected.
	}
	else if(Substrate::IsHiddenMaterialAssetConversionEnabled() && !bRequestedByUser)
	{
		RebuildShadingModelField(Material);
		return false; // This is to work with ShouldAllowSubstrateReset. So that a material authored with IsHiddenMaterialAssetConversionEnabled using the root node inputs can then be converted to substrate.
	}

	// Store current node post from the root node.
	FMaterialBuildData& BuildData = Material.GetPartial<FMaterialBuildData>();
	int32 CurrentNodePosX = BuildData.EditorX;
	int32 ConstantNodePosX = BuildData.EditorX;
	int32 ConstantNodePosY = BuildData.EditorY;
	const int32 TranslationOffsetX = 350.0f;
	auto SetPosXAndMoveReferenceToTheRight = [&](UMaterialExpression* Node)
	{
		Node->MaterialExpressionEditorX = CurrentNodePosX;
		CurrentNodePosX += TranslationOffsetX;
	};
	auto ReplaceNodeAndMoveToTheRight = [&](UMaterialExpression* NodeToReplace, UMaterialExpression* NewNode)
	{
		NewNode->MaterialExpressionEditorX = NodeToReplace->MaterialExpressionEditorX;
		NewNode->MaterialExpressionEditorY = NodeToReplace->MaterialExpressionEditorY;
		NodeToReplace->MaterialExpressionEditorX = NewNode->MaterialExpressionEditorX + TranslationOffsetX;
		CurrentNodePosX = FMath::Max(NodeToReplace->MaterialExpressionEditorX + TranslationOffsetX, CurrentNodePosX);
	};
	auto BeginConstantNodeLayout = [&]()
	{
		// Leave some space for constants
		CurrentNodePosX += TranslationOffsetX;
	};
	auto LaydownConstant = [&](UMaterialExpression* Node)
	{
		// Position the constant on the constant column, each one on top of each other
		Node->MaterialExpressionEditorX = ConstantNodePosX;
		Node->MaterialExpressionEditorY = ConstantNodePosY;
		ConstantNodePosY += Node->IsA<UMaterialExpressionConstant>() ? 80 : 200;
	};

	// Recommendation: use the non indexed version whenever possible. However, indexed version are mandatory for material function which do not have explicit input.
	auto ConnectionToIndexed = [](auto& OldNodeInput, UMaterialExpression* NewNode, uint32 NewInputIndex, uint32 OperationType = SUBSTRATE_MOVE_CONNECTION)
	{
		if (OldNodeInput.IsConnected())
		{
			NewNode->GetInput(NewInputIndex)->Connect(OldNodeInput.OutputIndex, OldNodeInput.Expression);
			if (OperationType == SUBSTRATE_MOVE_CONNECTION)
			{
				OldNodeInput.Expression = nullptr;
			}
		}
	};
	auto ConnectionTo = [](auto& OldNodeInput, FExpressionInput& NewNodeInput, uint32 OperationType = SUBSTRATE_MOVE_CONNECTION)
	{
		if (OldNodeInput.IsConnected())
		{
			NewNodeInput.Connect(OldNodeInput.OutputIndex, OldNodeInput.Expression);
			if (OperationType == SUBSTRATE_MOVE_CONNECTION)
			{
				OldNodeInput.Expression = nullptr;
			}
		}
	};
	auto ScalarMatInputConnectionToIndexed = [&](FScalarMaterialInput& OldNodeInput, UMaterialExpression* NewNode, uint32 NewInputIndex, EMaterialProperty Property, uint32 OperationType = SUBSTRATE_MOVE_CONNECTION)
	{
		FVector4f DefaultPinValue = FMaterialAttributeDefinitionMap::GetDefaultValue(Property);

		if (OldNodeInput.IsConnected())
		{
			ConnectionToIndexed(OldNodeInput, NewNode, NewInputIndex, OperationType);
		}
		else if (OldNodeInput.UseConstant && DefaultPinValue.X != OldNodeInput.Constant)
		{
			UMaterialExpressionConstant* ExpressionConstant = NewObject<UMaterialExpressionConstant>(&Material);
			ExpressionConstant->Material = &Material;
			EditorOnly->ExpressionCollection.AddExpression(ExpressionConstant);
			ExpressionConstant->R = OldNodeInput.Constant;
			NewNode->GetInput(NewInputIndex)->Connect(0, ExpressionConstant);
			if (OperationType == SUBSTRATE_MOVE_CONNECTION)
			{
				OldNodeInput.Expression = nullptr;
			}
			LaydownConstant(ExpressionConstant);
		}
	};
	auto ScalarMatInputConnectionTo = [&](FScalarMaterialInput& OldNodeInput, FExpressionInput& NewNodeInput, EMaterialProperty Property, uint32 OperationType = SUBSTRATE_MOVE_CONNECTION)
	{
		FVector4f DefaultPinValue = FMaterialAttributeDefinitionMap::GetDefaultValue(Property);

		if (OldNodeInput.IsConnected())
		{
			ConnectionTo(OldNodeInput, NewNodeInput, OperationType);
		}
		else if (OldNodeInput.UseConstant && DefaultPinValue.X != OldNodeInput.Constant)
		{
			UMaterialExpressionConstant* ExpressionConstant = NewObject<UMaterialExpressionConstant>(&Material);
			ExpressionConstant->Material = &Material;
			EditorOnly->ExpressionCollection.AddExpression(ExpressionConstant);
			ExpressionConstant->R = OldNodeInput.Constant;
			NewNodeInput.Connect(0, ExpressionConstant);
			if (OperationType == SUBSTRATE_MOVE_CONNECTION)
			{
				OldNodeInput.Expression = nullptr;
			}
			LaydownConstant(ExpressionConstant);
		}
	};
	auto ColorMatInputConnectionToIndexed = [&](FColorMaterialInput& OldNodeInput, UMaterialExpression* NewNode, uint32 NewInputIndex, EMaterialProperty Property, uint32 OperationType = SUBSTRATE_MOVE_CONNECTION)
	{
		FVector4f DefaultPinValue = FMaterialAttributeDefinitionMap::GetDefaultValue(Property);
		FLinearColor DefaultPinLinearColor = FLinearColor(DefaultPinValue.X, DefaultPinValue.Y, DefaultPinValue.Z);
		FLinearColor CurrentPinLinearColor = OldNodeInput.Constant;

		if (OldNodeInput.IsConnected())
		{
			ConnectionToIndexed(OldNodeInput, NewNode, NewInputIndex, OperationType);
		}
		else if (OldNodeInput.UseConstant && DefaultPinLinearColor != CurrentPinLinearColor)
		{
			UMaterialExpressionConstant3Vector* ExpressionConstant = NewObject<UMaterialExpressionConstant3Vector>(&Material);
			ExpressionConstant->Material = &Material;
			EditorOnly->ExpressionCollection.AddExpression(ExpressionConstant);
			ExpressionConstant->Constant = CurrentPinLinearColor;
			NewNode->GetInput(NewInputIndex)->Connect(0, ExpressionConstant);
			if (OperationType == SUBSTRATE_MOVE_CONNECTION)
			{
				OldNodeInput.Expression = nullptr;
			}
			LaydownConstant(ExpressionConstant);
		}
	};
	auto ColorMatInputConnectionTo = [&](FColorMaterialInput& OldNodeInput, FExpressionInput& NewNodeInput, EMaterialProperty Property, uint32 OperationType = SUBSTRATE_MOVE_CONNECTION)
	{
		FVector4f DefaultPinValue = FMaterialAttributeDefinitionMap::GetDefaultValue(Property);
		FLinearColor DefaultPinLinearColor = FLinearColor(DefaultPinValue.X, DefaultPinValue.Y, DefaultPinValue.Z);
		FLinearColor CurrentPinLinearColor = OldNodeInput.Constant;

		if (OldNodeInput.IsConnected())
		{
			ConnectionTo(OldNodeInput, NewNodeInput, OperationType);
		}
		else if (OldNodeInput.UseConstant && DefaultPinLinearColor != CurrentPinLinearColor)
		{
			UMaterialExpressionConstant3Vector* ExpressionConstant = NewObject<UMaterialExpressionConstant3Vector>(&Material);
			ExpressionConstant->Material = &Material;
			EditorOnly->ExpressionCollection.AddExpression(ExpressionConstant);
			ExpressionConstant->Constant = CurrentPinLinearColor;
			NewNodeInput.Connect(0, ExpressionConstant);
			if (OperationType == SUBSTRATE_MOVE_CONNECTION)
			{
				OldNodeInput.Expression = nullptr;
			}
			LaydownConstant(ExpressionConstant);
		}
	};
	auto Vector3MatInputConnectionToIndexed = [&](FVectorMaterialInput& OldNodeInput, UMaterialExpression* NewNode, uint32 NewInputIndex, EMaterialProperty Property, uint32 OperationType = SUBSTRATE_MOVE_CONNECTION)
	{
		FVector4f DefaultPinValue = FMaterialAttributeDefinitionMap::GetDefaultValue(Property);
		FVector3f DefaultPinVec3f = FVector3f(DefaultPinValue.X, DefaultPinValue.Y, DefaultPinValue.Z);
		FVector3f CurrentPinVec3f = FVector3f(OldNodeInput.Constant.X, OldNodeInput.Constant.Y, OldNodeInput.Constant.Z);

		if (OldNodeInput.IsConnected())
		{
			ConnectionToIndexed(OldNodeInput, NewNode, NewInputIndex, OperationType);
		}
		else if (OldNodeInput.UseConstant && DefaultPinVec3f != CurrentPinVec3f)
		{
			UMaterialExpressionConstant3Vector* ExpressionConstant = NewObject<UMaterialExpressionConstant3Vector>(&Material);
			ExpressionConstant->Material = &Material;
			EditorOnly->ExpressionCollection.AddExpression(ExpressionConstant);
			ExpressionConstant->Constant = CurrentPinVec3f;
			NewNode->GetInput(NewInputIndex)->Connect(0, ExpressionConstant);
			if (OperationType == SUBSTRATE_MOVE_CONNECTION)
			{
				OldNodeInput.Expression = nullptr;
			}
			LaydownConstant(ExpressionConstant);
		}
	};
	auto Vector3MatInputConnectionTo = [&](FVectorMaterialInput& OldNodeInput, FExpressionInput& NewNodeInput, EMaterialProperty Property, uint32 OperationType = SUBSTRATE_MOVE_CONNECTION)
	{
		FVector4f DefaultPinValue = FMaterialAttributeDefinitionMap::GetDefaultValue(Property);
		FVector3f DefaultPinVec3f = FVector3f(DefaultPinValue.X, DefaultPinValue.Y, DefaultPinValue.Z);
		FVector3f CurrentPinVec3f = FVector3f(OldNodeInput.Constant.X, OldNodeInput.Constant.Y, OldNodeInput.Constant.Z);

		if (OldNodeInput.IsConnected())
		{
			ConnectionTo(OldNodeInput, NewNodeInput, OperationType);
		}
		else if (OldNodeInput.UseConstant && DefaultPinVec3f != CurrentPinVec3f)
		{
			UMaterialExpressionConstant3Vector* ExpressionConstant = NewObject<UMaterialExpressionConstant3Vector>(&Material);
			ExpressionConstant->Material = &Material;
			EditorOnly->ExpressionCollection.AddExpression(ExpressionConstant);
			ExpressionConstant->Constant = CurrentPinVec3f;
			NewNodeInput.Connect(0, ExpressionConstant);
			if (OperationType == SUBSTRATE_MOVE_CONNECTION)
			{
				OldNodeInput.Expression = nullptr;
			}
			LaydownConstant(ExpressionConstant);
		}
	};

	bool bCustomNodesGathered = false;
	UMaterialExpressionThinTranslucentMaterialOutput* ThinTranslucentOutput = nullptr;
	UMaterialExpressionSingleLayerWaterMaterialOutput* SingleLayerWaterOutput = nullptr;
	UMaterialExpressionClearCoatNormalCustomOutput* ClearCoatBottomNormalOutput = nullptr;
	UMaterialExpressionTangentOutput* TangentOutput = nullptr;
	auto GatherCustomNodes = [&]()
	{
		if (!bCustomNodesGathered)
		{
			bCustomNodesGathered = true;
			TArray<class UMaterialExpressionCustomOutput*> CustomOutputExpressions;
			Material.GetPartial<FMaterialBuildEngineData>().GetAllCustomOutputExpressions(CustomOutputExpressions);
			for (UMaterialExpressionCustomOutput* Expression : CustomOutputExpressions)
			{
				// Gather custom output for thin translucency
				if (ThinTranslucentOutput == nullptr && Cast<UMaterialExpressionThinTranslucentMaterialOutput>(Expression))
				{
					ThinTranslucentOutput = Cast<UMaterialExpressionThinTranslucentMaterialOutput>(Expression);
				}

				// Gather custom output for single layer water
				if (SingleLayerWaterOutput == nullptr && Cast<UMaterialExpressionSingleLayerWaterMaterialOutput>(Expression))
				{
					SingleLayerWaterOutput = Cast<UMaterialExpressionSingleLayerWaterMaterialOutput>(Expression);
				}

				// Gather custom output for clear coat
				if (ClearCoatBottomNormalOutput == nullptr && Cast<UMaterialExpressionClearCoatNormalCustomOutput>(Expression))
				{
					ClearCoatBottomNormalOutput = Cast<UMaterialExpressionClearCoatNormalCustomOutput>(Expression);
				}

				// Gather custom output for tangent (unused atm)
				if (TangentOutput == nullptr && Cast<UMaterialExpressionTangentOutput>(Expression))
				{
					TangentOutput = Cast<UMaterialExpressionTangentOutput>(Expression);
				}

				if (ThinTranslucentOutput && SingleLayerWaterOutput && ClearCoatBottomNormalOutput && TangentOutput)
				{
					break;
				}
			}
		}
	};

	bool bInvalidateShader = false;
	bool bEmptyShader = false;
	// We only convert materials to substrate when IsHiddenMaterialAssetConversionEnabled is false.
	// However, we do run the Substrate conversion/update code to make sure material with FrontMaterial plugged in are still converted.
	if (Substrate::IsSubstrateEnabled() && (!Substrate::IsHiddenMaterialAssetConversionEnabled() || bRequestedByUser))
	{
		BeginConstantNodeLayout();

		// SSS Profile
		const bool bHasShadingModelMixture		= Material.ShadingModels.CountShadingModels() > 1;
		const bool bRequireSubsurfacePasses		= Material.ShadingModels.HasShadingModel(MSM_SubsurfaceProfile) || Material.ShadingModels.HasShadingModel(MSM_Subsurface) || Material.ShadingModels.HasShadingModel(MSM_PreintegratedSkin) || Material.ShadingModels.HasShadingModel(MSM_Eye);
		const bool bRequireNoSubsurfaceProfile	= !bHasShadingModelMixture && (Material.ShadingModel == MSM_Subsurface || Material.ShadingModel == MSM_PreintegratedSkin); // Insure there is no profile, as this would take priority otherwise

		// Empty material (i.e., material without any expression) can be 'patched' with UE4Legacy's MF in order to have correct visuals by default
		const bool bUpdateEmptyMaterial = bAllowEmptyMaterialUpdate && !Material.bUseMaterialAttributes && !EditorOnly->FrontMaterial.IsConnected() && Material.GetPartial<FMaterialBuildData>().GetExpressions().IsEmpty();

		bool bRelinkCustomOutputNodes = false;
		UMaterialExpressionSubstrateShadingModels* ConvertNode = nullptr;
		// Connect all the legacy pin into the conversion node
		{
			const bool bHasAnySubstrateNodes = Material.GetPartial<FMaterialBuildEngineData>().HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSubstrateBSDF>();
			if (Material.bUseMaterialAttributes && EditorOnly->MaterialAttributes.Expression && !EditorOnly->FrontMaterial.IsConnected() && !EditorOnly->MaterialAttributes.Expression->IsResultSubstrateMaterial(EditorOnly->MaterialAttributes.OutputIndex, {}) && !bHasAnySubstrateNodes) // M_Rifle cause issues there
			{
				UMaterialExpressionSubstrateConvertMaterialAttributes* ConvertAttributeNode = NewObject<UMaterialExpressionSubstrateConvertMaterialAttributes>(&Material);
				EditorOnly->ExpressionCollection.AddExpression(ConvertAttributeNode);
				ConvertAttributeNode->Material = &Material;
				SetPosXAndMoveReferenceToTheRight(ConvertAttributeNode);
				ConvertAttributeNode->SubsurfaceProfile = bRequireNoSubsurfaceProfile ? nullptr : Material.GetPartial<FMaterialInterfaceEngineData>().SubsurfaceProfile;

				// * Copy the material attribute connection to the conversion node.
				// * Leave the material attribute existing connection plugged to the root node, 
				//   so that other input (PixelDepthOffset, WorldPositionOffset, ...) get pull 
				//   from the material attributes node
				ConnectionTo(EditorOnly->MaterialAttributes, ConvertAttributeNode->MaterialAttributes, SUBSTRATE_COPY_CONNECTION);

				// Reconnect custom output to material attribute conversion node
				{
					check(ConvertAttributeNode);
					GatherCustomNodes();

					if (SingleLayerWaterOutput)
					{
						ConnectionTo(SingleLayerWaterOutput->ScatteringCoefficients,	ConvertAttributeNode->WaterScatteringCoefficients);
						ConnectionTo(SingleLayerWaterOutput->AbsorptionCoefficients,	ConvertAttributeNode->WaterAbsorptionCoefficients);
						ConnectionTo(SingleLayerWaterOutput->PhaseG,					ConvertAttributeNode->WaterPhaseG);
						ConnectionTo(SingleLayerWaterOutput->ColorScaleBehindWater,		ConvertAttributeNode->ColorScaleBehindWater);
					}
				}

				// If the graph contains a 'tangent output' node and uses 'eye' shading model, we add the custom tangent to the material attribute list
				const bool bRequireCustomTangent = Material.ShadingModels.HasShadingModel(MSM_Eye) && TangentOutput;
				if (bRequireCustomTangent)
				{
					const FGuid MaterialAttributeGuid = FMaterialAttributeDefinitionMap::GetID(MP_MaterialAttributes);
					const FGuid CustomEyeTangentGuid = FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("CustomEyeTangent"));

					UMaterialExpressionSetMaterialAttributes* SetAttributesNode = NewObject<UMaterialExpressionSetMaterialAttributes>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(SetAttributesNode); // Add the SetAttributesNode to ensure the MaterialAttribute input are correctly tracked & cached
					SetAttributesNode->Material = &Material;
					SetAttributesNode->Inputs[0].Connect(0, EditorOnly->MaterialAttributes.Expression);
					SetAttributesNode->AttributeSetTypes.Add(CustomEyeTangentGuid);
					SetAttributesNode->Inputs.Add(TangentOutput->Input);

					// Connect to conversion node
					ConvertAttributeNode->MaterialAttributes.Connect(0, SetAttributesNode);

					// Connect to root node
					EditorOnly->MaterialAttributes.Connect(0, SetAttributesNode);
				}

				// Connect converted Substrate data to root node
				EditorOnly->FrontMaterial.Connect(0, ConvertAttributeNode);

				// Shading Model
				// * either use the shader graph expression 
				// * or add a constant shading model
				if (Material.ShadingModel == MSM_FromMaterialExpression)
				{
					ConvertAttributeNode->ShadingModelOverride = MSM_FromMaterialExpression;
				}
				else
				{
					// Store Substrate shading model of the converted material. 
					check(Material.ShadingModels.CountShadingModels() == 1);
					ConvertAttributeNode->ShadingModelOverride = Material.ShadingModel;

					// Apply is thin surface if needed
					if (Material.ShadingModel == MSM_TwoSidedFoliage)
					{
						Material.bIsThinSurface = true;
					}
				}

				if (Material.MaterialDomain == MD_DeferredDecal)
				{
					// For now we don't enforce shading model since it could be driven by expression and we don't have much 
					// control on this, but only DefaultLit should be supported.

					// Now pass through the convert to decal node, which flag the material as SSM_Decal, which will set the domain to Decal.
					UMaterialExpressionSubstrateConvertToDecal* ConvertToDecalNode = NewObject<UMaterialExpressionSubstrateConvertToDecal>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(ConvertToDecalNode);
					ConvertAttributeNode->Material = &Material;
					ReplaceNodeAndMoveToTheRight(ConvertAttributeNode, ConvertToDecalNode);
					ConvertToDecalNode->DecalMaterial.Connect(0, ConvertAttributeNode);

					EditorOnly->FrontMaterial.Connect(0, ConvertToDecalNode);
				}

				Material.BlendMode = ConvertLegacyBlendMode(Material.BlendMode, Material.ShadingModels);
				Material.RefractionCoverageMode = RCM_CoverageIgnored;
				bInvalidateShader = true;
			}
			else if (bUpdateEmptyMaterial)
			{
				// Empty material: Create by default a slab node
				UMaterialFunction* DefaultMF = LoadObject<UMaterialFunction>(nullptr, TEXT("/Engine/Functions/Substrate/SMF_UE4Legacy.SMF_UE4Legacy")); 
				if (DefaultMF)
				{
					DefaultMF->UpdateFromFunctionResource();
					DefaultMF->PostEditChange();
					DefaultMF->ConditionalPostLoad();

					UMaterialExpressionMaterialFunctionCall* MFCallNode = NewObject<UMaterialExpressionMaterialFunctionCall>(&Material);
					if (MFCallNode->SetMaterialFunction(DefaultMF))
					{
						// This is needed for input/output expressions to be set correctly, otherwise compilation will fail.
						EditorOnly->ExpressionCollection.AddExpression(MFCallNode);

						SetPosXAndMoveReferenceToTheRight(MFCallNode);
						EditorOnly->FrontMaterial.Connect(0, MFCallNode);

						MFCallNode->UpdateFromFunctionResource();
						MFCallNode->PostEditChange();
						MFCallNode->ConditionalPostLoad();

						ColorMatInputConnectionToIndexed(EditorOnly->BaseColor,		MFCallNode, 0, MP_BaseColor);
						ScalarMatInputConnectionToIndexed(EditorOnly->Metallic,		MFCallNode, 1, MP_Metallic);
						ScalarMatInputConnectionToIndexed(EditorOnly->Specular,		MFCallNode, 2, MP_Specular);
						ScalarMatInputConnectionToIndexed(EditorOnly->Roughness,	MFCallNode, 3, MP_Roughness);
						Vector3MatInputConnectionToIndexed(EditorOnly->Normal,		MFCallNode, 4, MP_Normal);
						ColorMatInputConnectionToIndexed(EditorOnly->EmissiveColor,	MFCallNode, 5, MP_EmissiveColor);
						ScalarMatInputConnectionToIndexed(EditorOnly->Opacity,		MFCallNode, 6, MP_Opacity);
					}
				}
				else
				{
					// Or if it cannot be found, a slab node
					UMaterialExpressionSubstrateSlabBSDF* SlabNode = NewObject<UMaterialExpressionSubstrateSlabBSDF>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(SlabNode);
					SlabNode->Material = &Material;
					SetPosXAndMoveReferenceToTheRight(SlabNode);
					EditorOnly->FrontMaterial.Connect(0, SlabNode);
				}
				bRelinkCustomOutputNodes = false;
				bInvalidateShader = true;
				bEmptyShader = true;
			}
			else if (!Material.bUseMaterialAttributes && !EditorOnly->FrontMaterial.IsConnected() && !bHasAnySubstrateNodes)
			{
				if (Material.MaterialDomain == MD_Surface)
				{
					ConvertNode = NewObject<UMaterialExpressionSubstrateShadingModels>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(ConvertNode); // Add the SetAttributesNode to ensure the MaterialAttribute input are correctly tracked & cached
					ConvertNode->Material = &Material;
					SetPosXAndMoveReferenceToTheRight(ConvertNode);
					ConvertNode->SubsurfaceProfile = bRequireNoSubsurfaceProfile ? nullptr : Material.GetPartial<FMaterialInterfaceEngineData>().SubsurfaceProfile;
					ColorMatInputConnectionTo(EditorOnly->BaseColor,			ConvertNode->BaseColor,			MP_BaseColor);
					ScalarMatInputConnectionTo(EditorOnly->Metallic,			ConvertNode->Metallic,			MP_Metallic);
					ScalarMatInputConnectionTo(EditorOnly->Specular,			ConvertNode->Specular,			MP_Specular);
					ScalarMatInputConnectionTo(EditorOnly->Roughness,			ConvertNode->Roughness,			MP_Roughness);
					ScalarMatInputConnectionTo(EditorOnly->Anisotropy,			ConvertNode->Anisotropy,		MP_Anisotropy);
					ColorMatInputConnectionTo(EditorOnly->EmissiveColor,		ConvertNode->EmissiveColor,		MP_EmissiveColor);
					Vector3MatInputConnectionTo(EditorOnly->Normal,				ConvertNode->Normal,			MP_Normal, SUBSTRATE_COPY_CONNECTION);
					Vector3MatInputConnectionTo(EditorOnly->Tangent,			ConvertNode->Tangent,			MP_Tangent);
					ColorMatInputConnectionTo(EditorOnly->SubsurfaceColor,		ConvertNode->SubSurfaceColor,	MP_SubsurfaceColor);
					ScalarMatInputConnectionTo(EditorOnly->ClearCoat,			ConvertNode->ClearCoat,			MP_CustomData0);
					ScalarMatInputConnectionTo(EditorOnly->ClearCoatRoughness,	ConvertNode->ClearCoatRoughness,MP_CustomData1);
					ScalarMatInputConnectionTo(EditorOnly->Opacity,				ConvertNode->Opacity,			MP_Opacity, SUBSTRATE_COPY_CONNECTION);	// We only copy, to keep Opacity on the root node in case BLEND_AlphaComposite is selected.
					bRelinkCustomOutputNodes = true;
			
					// Shading Model
					// * either use the shader graph expression 
					// * or add a constant shading model
					if (Material.ShadingModel == MSM_FromMaterialExpression)
					{
						if (!EditorOnly->ShadingModelFromMaterialExpression.IsConnected())
						{
							ConvertNode->ShadingModelOverride = MSM_DefaultLit;
						}
						else
						{
							// Reconnect the shading model expression. 
							// Note: assign the expression directly, as using ConvertNode->GetInput(19)->Connect(..) causes the expression to not be assigned
							ConvertNode->ShadingModel.Connect(EditorOnly->ShadingModelFromMaterialExpression.OutputIndex, EditorOnly->ShadingModelFromMaterialExpression.Expression);
						}

						// Store Substrate shading model of the converted material. 
						GatherCustomNodes();
						if (SingleLayerWaterOutput)
						{
							Material.ShadingModels.AddShadingModel(MSM_SingleLayerWater);
						}

						check(Material.ShadingModels.CountShadingModels() >= 1);
					}
					else
					{
						ConvertNode->ShadingModelOverride = Material.ShadingModel;
						check(Material.ShadingModels.CountShadingModels() == 1);

						if (Material.ShadingModel == MSM_TwoSidedFoliage)
						{
							Material.bIsThinSurface = true;
						}
					}

					EditorOnly->FrontMaterial.Connect(0, ConvertNode);

					bInvalidateShader = true;
				}
				else if (Material.MaterialDomain == MD_Volume)
				{
					UMaterialExpressionSubstrateVolumetricFogCloudBSDF* VolBSDF = NewObject<UMaterialExpressionSubstrateVolumetricFogCloudBSDF>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(VolBSDF);
					VolBSDF->Material = &Material;
					SetPosXAndMoveReferenceToTheRight(VolBSDF);
					ColorMatInputConnectionTo(EditorOnly->BaseColor,		VolBSDF->Albedo,			MP_BaseColor);	
					ColorMatInputConnectionTo(EditorOnly->SubsurfaceColor,	VolBSDF->Extinction,		MP_SubsurfaceColor);
					ColorMatInputConnectionTo(EditorOnly->EmissiveColor,	VolBSDF->EmissiveColor,		MP_EmissiveColor);	
					ScalarMatInputConnectionTo(EditorOnly->AmbientOcclusion,VolBSDF->AmbientOcclusion,	MP_AmbientOcclusion);

					VolBSDF->bEmissiveOnly = Material.ShadingModel == MSM_Unlit;

					// SUBSTRATE_TODO remove the VolumetricAdvancedOutput node and add the input onto FogCloudBSDF even if only used by the cloud renderer?
					EditorOnly->FrontMaterial.Connect(0, VolBSDF);
					bInvalidateShader = true;
				}
				else if (Material.MaterialDomain == MD_LightFunction)
				{
					// Some materials don't have their shading mode set correctly to Unlit. Since only Unlit is supported, forcing it here.
					Material.ShadingModel = MSM_Unlit;
					Material.ShadingModels.ClearShadingModels();
					Material.ShadingModels.AddShadingModel(MSM_Unlit);

					// Only Emissive & Opacity are valid input for PostProcess material
					UMaterialExpressionSubstrateLightFunction* LightFunctionNode = NewObject<UMaterialExpressionSubstrateLightFunction>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(LightFunctionNode);
					LightFunctionNode->Material = &Material;
					SetPosXAndMoveReferenceToTheRight(LightFunctionNode);
					ColorMatInputConnectionTo(EditorOnly->EmissiveColor, LightFunctionNode->Color, MP_EmissiveColor);

					EditorOnly->FrontMaterial.Connect(0, LightFunctionNode);
					bInvalidateShader = true;
				}
				else if (Material.MaterialDomain == MD_PostProcess)
				{
					// Some materials don't have their shading mode set correctly to Unlit. Since only Unlit is supported, forcing it here.
					Material.ShadingModel = MSM_Unlit;
					Material.ShadingModels.ClearShadingModels();
					Material.ShadingModels.AddShadingModel(MSM_Unlit);

					if (Material.MaterialDomain == MD_PostProcess && !Material.IsPostProcessMaterialOutputingAlpha())
					{
						Material.BlendMode = BLEND_Opaque;
					}

					UMaterialExpressionSubstratePostProcess* PostProcNode = NewObject<UMaterialExpressionSubstratePostProcess>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(PostProcNode);
					PostProcNode->Material = &Material;
					SetPosXAndMoveReferenceToTheRight(PostProcNode);

					ColorMatInputConnectionTo(EditorOnly->EmissiveColor, PostProcNode->Color, MP_EmissiveColor);
					ScalarMatInputConnectionTo(EditorOnly->Opacity, PostProcNode->Opacity, MP_Opacity, SUBSTRATE_COPY_CONNECTION);	// We only copy, to keep Opacity on the root node in case BLEND_AlphaComposite is selected.

					EditorOnly->FrontMaterial.Connect(0, PostProcNode);
					bInvalidateShader = true;
				}
				else if (Material.MaterialDomain == MD_DeferredDecal)
				{
					// Some decal materials don't have their shading mode set correctly to DefaultLit. Since only DefaultLit is supported, forcing it here.
					Material.ShadingModel = MSM_DefaultLit;
					Material.ShadingModels.ClearShadingModels();
					Material.ShadingModels.AddShadingModel(MSM_DefaultLit);

					ConvertNode = NewObject<UMaterialExpressionSubstrateShadingModels>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(ConvertNode);
					ConvertNode->Material = &Material;
					SetPosXAndMoveReferenceToTheRight(ConvertNode);
					ColorMatInputConnectionTo(EditorOnly->BaseColor,			ConvertNode->BaseColor,			MP_BaseColor);
					ScalarMatInputConnectionTo(EditorOnly->Metallic,			ConvertNode->Metallic,			MP_Metallic);
					ScalarMatInputConnectionTo(EditorOnly->Specular,			ConvertNode->Specular,			MP_Specular);
					ScalarMatInputConnectionTo(EditorOnly->Roughness,			ConvertNode->Roughness,			MP_Roughness);
					ScalarMatInputConnectionTo(EditorOnly->Anisotropy,			ConvertNode->Anisotropy,		MP_Anisotropy);
					ColorMatInputConnectionTo(EditorOnly->EmissiveColor,		ConvertNode->EmissiveColor,		MP_EmissiveColor);
					Vector3MatInputConnectionTo(EditorOnly->Normal,				ConvertNode->Normal,			MP_Normal, SUBSTRATE_COPY_CONNECTION);
					Vector3MatInputConnectionTo(EditorOnly->Tangent,			ConvertNode->Tangent,			MP_Tangent);
					ColorMatInputConnectionTo(EditorOnly->SubsurfaceColor,		ConvertNode->SubSurfaceColor,	MP_SubsurfaceColor);
					ScalarMatInputConnectionTo(EditorOnly->ClearCoat,			ConvertNode->ClearCoat,			MP_CustomData0);
					ScalarMatInputConnectionTo(EditorOnly->ClearCoatRoughness,	ConvertNode->ClearCoatRoughness,MP_CustomData1);
					ScalarMatInputConnectionTo(EditorOnly->Opacity,				ConvertNode->Opacity,			MP_Opacity, SUBSTRATE_COPY_CONNECTION);	// We only copy, to keep Opacity on the root node in case BLEND_AlphaComposite is selected.

					// Add constant for the Unlit shading model
					ConvertNode->ShadingModelOverride = Material.ShadingModel;
					check(Material.ShadingModels.CountShadingModels() == 1);

					// Now pass through the convert to decal node, which flag the material as SSM_Decal, which will set the domain to Decal.
					UMaterialExpressionSubstrateConvertToDecal* ConvertToDecalNode= NewObject<UMaterialExpressionSubstrateConvertToDecal>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(ConvertToDecalNode);
					ConvertToDecalNode->Material = &Material;
					ReplaceNodeAndMoveToTheRight(ConvertToDecalNode, ConvertNode);
					ConvertToDecalNode->DecalMaterial.Connect(0, ConvertNode);

					EditorOnly->FrontMaterial.Connect(0, ConvertToDecalNode);
					bInvalidateShader = true;
				}
				else if (Material.MaterialDomain == MD_UI)
				{
					// Some materials don't have their shading mode set correctly to Unlit. Since only Unlit is supported, forcing it here.
					Material.ShadingModel = MSM_Unlit;
					Material.ShadingModels.ClearShadingModels();
					Material.ShadingModels.AddShadingModel(MSM_Unlit);

					UMaterialExpressionSubstrateUI* UINode = NewObject<UMaterialExpressionSubstrateUI>(&Material);
					EditorOnly->ExpressionCollection.AddExpression(UINode);
					UINode->Material = &Material;
					SetPosXAndMoveReferenceToTheRight(UINode);
					ColorMatInputConnectionTo(EditorOnly->EmissiveColor,UINode->Color,	MP_EmissiveColor);
					ScalarMatInputConnectionTo(EditorOnly->Opacity,		UINode->Opacity,MP_Opacity, SUBSTRATE_COPY_CONNECTION);	// We only copy, to keep Opacity on the root node in case BLEND_AlphaComposite is selected.

					EditorOnly->FrontMaterial.Connect(0, UINode);
					bInvalidateShader = true;
				}

				Material.BlendMode = ConvertLegacyBlendMode(Material.BlendMode, Material.ShadingModels);
				Material.RefractionCoverageMode = RCM_CoverageIgnored;
			}
		}

		if (bRelinkCustomOutputNodes)
		{
			check(ConvertNode);
			GatherCustomNodes();

			if (ThinTranslucentOutput)
			{
				FExpressionInput* TransmittanceColorInput = &ThinTranslucentOutput->TransmittanceColor;
				FExpressionInput* ThinTranslucentSurfaceCoverageInput = &ThinTranslucentOutput->SurfaceCoverage;
				if (TransmittanceColorInput && TransmittanceColorInput->IsConnected())
				{
					ConvertNode->TransmittanceColor.Connect(TransmittanceColorInput->OutputIndex, TransmittanceColorInput->Expression);
				}
				if (ThinTranslucentSurfaceCoverageInput && ThinTranslucentSurfaceCoverageInput->IsConnected())
				{
					ConvertNode->ThinTranslucentSurfaceCoverage.Connect(ThinTranslucentSurfaceCoverageInput->OutputIndex, ThinTranslucentSurfaceCoverageInput->Expression);
				}
			}
			if (SingleLayerWaterOutput)
			{
				ConnectionTo(SingleLayerWaterOutput->ScatteringCoefficients,	ConvertNode->WaterScatteringCoefficients);
				ConnectionTo(SingleLayerWaterOutput->AbsorptionCoefficients,	ConvertNode->WaterAbsorptionCoefficients);
				ConnectionTo(SingleLayerWaterOutput->PhaseG,					ConvertNode->WaterPhaseG);
				ConnectionTo(SingleLayerWaterOutput->ColorScaleBehindWater,		ConvertNode->ColorScaleBehindWater);
			}
			if (ClearCoatBottomNormalOutput)
			{
				ConnectionTo(ClearCoatBottomNormalOutput->Input, ConvertNode->ClearCoatNormal, SUBSTRATE_COPY_CONNECTION);
			}
			if (TangentOutput)
			{
				ConnectionTo(TangentOutput->Input, ConvertNode->Tangent, SUBSTRATE_COPY_CONNECTION);
			}
		}
	}

	// Glint conversion parametrization
	if (EditorOnly->SubstrateVersion < 0)
	{
		// This is now done in ConvertSlabExpressionGlintDensity() during the material's PostLoad() function
		// This conversion change SubstrateVersion from -1 -> 0
	}
	//else if (EditorOnly->SubstrateVersion < 1)
	//{ [...] }

	if (bInvalidateShader)
	{
		// Now force the material to recompile and we use a hash of the original StateId.
		// This is to avoid having different StateId each time we load the material and to not forever recompile it, i.e. use a cached version.
		static constexpr FGuid LegacyToSubstrateConversionGuid(TEXT("0DAD35FE-21AE-4274-8B41-6C9D47285D8A"));
		Material.ReleaseResourcesAndMutateDDCKey(LegacyToSubstrateConversionGuid);
	}

	// For rebuild the shading mode since we have change it
	RebuildShadingModelField(Material);

	if (bInvalidateShader)
	{
		// Set the root node position.
		BuildData.EditorX = CurrentNodePosX;

		// We might have moved connections above so update the CachedExpressionData from the EditorOnly connection data (ground truth).
		Material.UpdateCachedExpressionData();
	}

	// Store the versions, 
	if (bInvalidateShader)
	{
		// 1. Store current Substrate version
		EditorOnly->SubstrateVersion = GetSubstrateVersion();

		// 2. Store current Substrate conversion version
		const bool bIsUpToDate = EditorOnly->SubstrateConversionVersion == GetSubstrateNoConversionVersion() || EditorOnly->SubstrateConversionVersion == GetSubstrateConversionVersion();
		if (!bIsUpToDate)
		{
			if (bEmptyShader) // == new shader
			{
				EditorOnly->SubstrateConversionVersion = GetSubstrateNoConversionVersion();
			}
			else // == Converted shader
			{
				EditorOnly->SubstrateConversionVersion = GetSubstrateConversionVersion();
				EditorOnly->bIsSubsutrateAutoConvertedAndNotSaved = true;
			}
		}
	}

	return bInvalidateShader;
}

void FMaterialBuildEngineFixups::RebuildShadingModelField(UMaterial& Owner)
{
	Owner.ShadingModels.ClearShadingModels();
	UMaterialEditorOnlyData* EditorOnly = Owner.GetEditorOnlyData();

	if (Substrate::IsSubstrateEnabled() && EditorOnly->FrontMaterial.IsConnected())
	{
		FSubstrateMaterialInfo SubstrateMaterialInfo = GetSubstrateMaterialInfo(EditorOnly);
		UpdatePropertyConnectedMask(SubstrateMaterialInfo, Owner.CachedExpressionData.Get());

		const bool bIsMaterialFunctionPreview = ::IsPreviewUnlitMaterial(&Owner);

		if (SubstrateMaterialInfo.IsValid() && SubstrateMaterialInfo.GetSubstrateTreeOutOfStackDepthOccurred())
		{
			SubstrateMaterialInfo.AddShadingModel(SSM_Unlit);
			Owner.MaterialDomain = EMaterialDomain::MD_Surface;
			Owner.ShadingModel = MSM_Unlit;
			Owner.ShadingModels.AddShadingModel(MSM_Unlit);
			Owner.CancelOutstandingCompilation();
			UE_LOGF(LogMaterial, Error, "%ls: Substrate - Cyclic graph detected when we only support acyclic graph.", *Owner.GetName());
			return;
		}

		bool bSanitizeMaterial = false;
		if (!SubstrateMaterialInfo.IsValid() && !SubstrateMaterialInfo.HasShadingModelFromExpression() )
		{
			bSanitizeMaterial = true;
			UE_LOGF(LogMaterial, Error, "%ls: Material information is invalid.", *Owner.GetName());
		}

		if (SubstrateMaterialInfo.HasShadingModel(SSM_Decal))
		{
			// Keep the decals information and remove the shading from expression part 
			// since we are going to bake down the material to a single slab using parameter blending.
			SubstrateMaterialInfo.SetShadingModelFromExpression(false);
		}

		if (SubstrateMaterialInfo.CountShadingModels() > 1)
		{
			if (SubstrateMaterialInfo.HasShadingModelFromExpression())
			{
				if (Owner.BlendMode == EBlendMode::BLEND_Opaque || Owner.BlendMode == EBlendMode::BLEND_Masked)
				{
					// Nothing
				}
				else
				{
					// For transparent, we will fall back to use DefaultLit with simple volumetric
					bSanitizeMaterial = true;
				}
			}
			else if (SubstrateMaterialInfo.CountShadingModels() == 2 && SubstrateMaterialInfo.HasShadingModel(ESubstrateShadingModel::SSM_DefaultLit) && SubstrateMaterialInfo.HasShadingModel(ESubstrateShadingModel::SSM_SubsurfaceMFP))
			{
				if (Owner.BlendMode == EBlendMode::BLEND_Opaque || Owner.BlendMode == EBlendMode::BLEND_Masked)
				{
					SubstrateMaterialInfo.SetSingleShadingModel(SSM_SubsurfaceMFP);	// We only consider SSS subsurface post process for opaque materials.
				}
				else
				{
					bSanitizeMaterial = true;										// For transparent, we will fall back to use DefaultLit with simple volumetric
				}
			}
			else if (SubstrateMaterialInfo.CountShadingModels() == 2 && SubstrateMaterialInfo.HasShadingModel(ESubstrateShadingModel::SSM_DefaultLit) && SubstrateMaterialInfo.HasShadingModel(ESubstrateShadingModel::SSM_SubsurfaceProfile))
			{
				if (Owner.BlendMode == EBlendMode::BLEND_Opaque || Owner.BlendMode == EBlendMode::BLEND_Masked)
				{
					SubstrateMaterialInfo.SetSingleShadingModel(SSM_SubsurfaceProfile);// We only consider SSS subsurface post process for opaque materials.
				}
				else
				{
					bSanitizeMaterial = true;										// For transparent, we will fall back to use DefaultLit with simple volumetric
				}
			}
			else if (SubstrateMaterialInfo.CountShadingModels() > 1 && SubstrateMaterialInfo.HasShadingModel(ESubstrateShadingModel::SSM_SubsurfaceMFP))
			{
				// When we gather the worst case slab material, we can hit multiple shading models when gathering from multiple BSDF possibilities of switch nodes.
				// We do not want to sanitize the material in this case, but only keep the worst case: subsurface with all potential features on a slab.
				if (Owner.BlendMode == EBlendMode::BLEND_Opaque || Owner.BlendMode == EBlendMode::BLEND_Masked)
				{
					// We only consider SSS subsurface post process for opaque materials. This can also be triggered by switch node accumulating multiple slab node.
					// We still keep all the other material info to consider the worst case when encountering multiple shading models. And we also keep around the encountered subsurface profiles.
					SubstrateMaterialInfo.SetSingleShadingModel(SSM_SubsurfaceMFP);
				}
				else
				{
					// For transparent, we will fall back to use DefaultLit worst case with simple volumetric.
					bSanitizeMaterial = true;
				}
			}
			else if (SubstrateMaterialInfo.CountShadingModels() > 1 && SubstrateMaterialInfo.HasShadingModel(ESubstrateShadingModel::SSM_SubsurfaceProfile))
			{
				// When we gather the worst case slab material, we can hit multiple shading models when gathering from multiple BSDF possibilities of switch nodes.
				// We do not want to sanitize the material in this case, but only keep the worst case: subsurface with all potential features on a slab.
				if (Owner.BlendMode == EBlendMode::BLEND_Opaque || Owner.BlendMode == EBlendMode::BLEND_Masked)
				{
					// We only consider SSS subsurface post process for opaque materials. This can also be triggered by switch node accumulating multiple slab node.
					// We still keep all the other material info to consider the worst case when encountering multiple shading models. And we also keep around the encountered subsurface profiles.
					SubstrateMaterialInfo.SetSingleShadingModel(SSM_SubsurfaceProfile);
				}
				else
				{
					// For transparent, we will fall back to use DefaultLit worst case with simple volumetric.
					bSanitizeMaterial = true;
				}
			}
			else if (SubstrateMaterialInfo.CountShadingModels() == 2 && SubstrateMaterialInfo.HasShadingModel(ESubstrateShadingModel::SSM_Decal))
			{
				// If material has SSM_Decal it has to have 'decal' domain and DefaultLit shading model
				if (Owner.MaterialDomain != MD_DeferredDecal || !SubstrateMaterialInfo.HasShadingModel(SSM_DefaultLit))
				{
					bSanitizeMaterial = true;
				}

				// If blend mode is not one of the translucent blend modes, force sanitization
				if (!(IsTranslucentOnlyBlendMode(Owner.BlendMode) || Owner.BlendMode == BLEND_AlphaComposite || IsModulateBlendMode(Owner.BlendMode)))
				{
					bSanitizeMaterial = true;
				}
			}
			else if (SubstrateMaterialInfo.CountShadingModels() > 1 && Owner.MaterialDomain == MD_Surface)
			{
				// Some BSDF such as Eye relies on the subsurface post process to recover its diffuse albedo (see AdjustBaseColorAndSpecularColorForSubsurfaceProfileLighting).
				// That post process is only scheduled when a subsurface shading model is present in the view (see GetUseSubsurfaceProfileShadingModelMask), so we must keep MSM_Eye in the shading model field for the pass to be triggered.
				// This happens for instance when a Substrate Select node can output either a Toon or an Eye BSDF per pixel, we keep the shading model that matters.
				auto AppendScreenSpaceSubsurfaceScatteringModels = [&Owner, &SubstrateMaterialInfo]()
				{
					if (Owner.BlendMode == EBlendMode::BLEND_Opaque || Owner.BlendMode == EBlendMode::BLEND_Masked) // SSSSS only is applied in this case.
					{
						if (SubstrateMaterialInfo.HasShadingModel(SSM_SubsurfaceProfile))
						{
							Owner.ShadingModels.AddShadingModel(MSM_SubsurfaceProfile);
						}
						if (SubstrateMaterialInfo.HasShadingModel(SSM_Eye))
						{
							Owner.ShadingModels.AddShadingModel(MSM_Eye);
						}
					}
				};

				if (SubstrateMaterialInfo.HasShadingModel(SSM_Toon))
				{
					// Using default lit here would be fine but on mobile we need to know if a specific substrate material is used together in order to know when Toon shading pixels can be present and needs to be rendered.
					// We also append the MSM_DefaultLit model in case this is used with a Substrate Select node. SUBSTRATE_TODO: make that more general?
					// So Toon shading uses Strata on top of existing model that can be accounted for on mobile using the r.Mobile.ShadingModelsMask. 
					Owner.ShadingModel = MSM_Strata;
					Owner.ShadingModels.AddShadingModel(MSM_Strata);
					Owner.ShadingModels.AddShadingModel(MSM_DefaultLit);
					// Do not sanitize, we want to keep what is in the info such as all the profiles.

					AppendScreenSpaceSubsurfaceScatteringModels();
				}
				else if (Owner.BlendMode == EBlendMode::BLEND_Opaque || Owner.BlendMode == EBlendMode::BLEND_Masked)
				{
					AppendScreenSpaceSubsurfaceScatteringModels();

					// Case with SSS Profile or SSS MFP are already been handled by above cases. Simply fallback onto DefaultLit
					SubstrateMaterialInfo.SetSingleShadingModel(SSM_DefaultLit);
				}
				else
				{
					// For transparent, we will fall back to use DefaultLit worst case with simple volumetric.
					bSanitizeMaterial = true;
				}
			}
			else
			{
				// Clear the material to default Lit
				bSanitizeMaterial = true;
				UE_LOGF(LogMaterial, Error, "%ls: Material has more than a single material represented.", *Owner.GetName());
			}
		}

		if ((SubstrateMaterialInfo.HasOnlyShadingModel(SSM_SubsurfaceMFP) || SubstrateMaterialInfo.HasOnlyShadingModel(SSM_SubsurfaceProfile)) 
			&& (Owner.BlendMode != EBlendMode::BLEND_Opaque && Owner.BlendMode != EBlendMode::BLEND_Masked))
		{
			// For transparent, we will fall back to use DefaultLit with simple volumetric
			bSanitizeMaterial = true;
		}

		if (bSanitizeMaterial)
		{
			const FSubstrateMaterialInfo PreSanitizeSubstrateMaterialInfo = SubstrateMaterialInfo;
			SubstrateMaterialInfo = FSubstrateMaterialInfo();
			SubstrateMaterialInfo.AddShadingModel(SSM_DefaultLit);

			if (Owner.MaterialDomain == MD_DeferredDecal || PreSanitizeSubstrateMaterialInfo.HasShadingModel(SSM_Decal))
			{
				SubstrateMaterialInfo.AddShadingModel(SSM_Decal);
			}
			else if (Owner.MaterialDomain == MD_LightFunction)
			{
				SubstrateMaterialInfo.AddShadingModel(SSM_LightFunction);
			}
			else if (Owner.MaterialDomain == MD_Volume)
			{
				SubstrateMaterialInfo.AddShadingModel(SSM_VolumetricFogCloud);
			}
			else if (Owner.MaterialDomain == MD_PostProcess)
			{
				SubstrateMaterialInfo.AddShadingModel(SSM_PostProcess);
			}
			else if (Owner.MaterialDomain == MD_UI)
			{
				SubstrateMaterialInfo.AddShadingModel(SSM_UI);
			}
			else if (Owner.MaterialDomain == MD_RuntimeVirtualTexture)
			{
				// TODO
			}
			else if (Owner.MaterialDomain == MD_Surface)
			{
				// Nothing to do, the node should have added its own type. And if not type but from expression, we are going to generate that below.
				//AddSurfaceSubstrateShadingModelFromMaterialShadingModel(SubstrateMaterialInfo, ShadingModel);
			}
		}
		
		if (SubstrateMaterialInfo.HasShadingModelFromExpression())
		{
			Owner.MaterialDomain = EMaterialDomain::MD_Surface;
			Owner.ShadingModel = MSM_FromMaterialExpression;

			{
				TArray<UMaterialExpressionShadingModel*> ShadingModelExpressions;
				Owner.GetPartial<FMaterialBuildEngineData>().GetAllExpressionsInMaterialAndFunctionsOfType(ShadingModelExpressions);

				for (UMaterialExpressionShadingModel* MatExpr : ShadingModelExpressions)
				{
					// Ensure the Shading model is valid
					if (MatExpr->ShadingModel < MSM_NUM)
					{
						Owner.ShadingModels.AddShadingModel(MatExpr->ShadingModel);
						AddSurfaceSubstrateShadingModelFromMaterialShadingModel(SubstrateMaterialInfo, MatExpr->ShadingModel);
					}
				}

				// If no expressions have been found, set a default
				if (!Owner.ShadingModels.IsValid())
				{
					Owner.ShadingModels.AddShadingModel(MSM_DefaultLit);
					AddSurfaceSubstrateShadingModelFromMaterialShadingModel(SubstrateMaterialInfo, MSM_DefaultLit);
				}
			}
		}
		else
		{
			if (bIsMaterialFunctionPreview)
			{
				// Keep material domain selected from the preview window and set unlit for preview to work.
				Owner.ShadingModel = MSM_Unlit;
			}
			// Now derive some properties from the material into the legacy fields
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_Unlit))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_Unlit;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_DefaultLit))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_DefaultLit;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_SubsurfaceProfile) || SubstrateMaterialInfo.HasOnlyShadingModel(SSM_SubsurfaceMFP))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_SubsurfaceProfile;
				if (Owner.BlendMode != EBlendMode::BLEND_Opaque && Owner.BlendMode != EBlendMode::BLEND_Masked)
				{
					UE_LOGF(LogMaterial, Error, "%ls: Material has subsurface data, and its blending mode is not set to Opaque or Masked. Forcing blend mode to Opaque.", *Owner.GetName());
					Owner.BlendMode = EBlendMode::BLEND_Opaque;
				}
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_SubsurfaceWrap))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_Subsurface;
				// This is a valid shading mode for both opaque/masked/translucent blend modes
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_SubsurfaceThinTwoSided))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_TwoSidedFoliage;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_ThinTranslucent))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_ThinTranslucent;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_VolumetricFogCloud))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Volume;
				// Volumetric shading model do support Unlit as an EmissiveOnly mode, on top of the lit mode.
				TArray<UMaterialExpressionSubstrateVolumetricFogCloudBSDF*> ShadingModelExpressions;
				Owner.GetPartial<FMaterialBuildEngineData>().GetAllExpressionsInMaterialAndFunctionsOfType(ShadingModelExpressions);
				if (ShadingModelExpressions.Num() > 0)
				{
					// We can only keep a single shading model due to an assert in UMaterialInstance::UpdateOverridableBaseProperties which want a single shading model for non material attribute workflow.
					UMaterialExpressionSubstrateVolumetricFogCloudBSDF* MatExpr = ShadingModelExpressions[0];
					Owner.ShadingModel = MatExpr->bEmissiveOnly ? MSM_Unlit : MSM_DefaultLit;
				}
				Owner.BlendMode = EBlendMode::BLEND_Additive;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_Hair))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_Hair;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_Eye))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_Eye;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_Cloth))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_Cloth;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_ClearCoat))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_ClearCoat;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_SingleLayerWater))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				Owner.ShadingModel = MSM_SingleLayerWater;
				if (Owner.BlendMode != EBlendMode::BLEND_Opaque && Owner.BlendMode != EBlendMode::BLEND_Masked)
				{
					Owner.BlendMode = EBlendMode::BLEND_Opaque;
				}
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_Toon))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_Surface;
				// Using default lit here would be fine but on mobile we need to know if a specific substrate material is used together in order to know when Toon shading pixels can be present and needs to be rendered.
				// So Toon shading uses Strata as shading model that can be accounted for on mobile using the r.Mobile.ShadingModelsMask. 
				Owner.ShadingModel = MSM_Strata;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_LightFunction))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_LightFunction;
				Owner.ShadingModel = MSM_Unlit;
				Owner.BlendMode = EBlendMode::BLEND_Opaque;
			}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_PostProcess))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_PostProcess;
				Owner.ShadingModel = MSM_Unlit;
				// We keep the blend mode resulting from ConvertLegacyToSubstrateBlendMode because post processes can be translucent.
				// However, we do force opaque mode if blending has been disabled via the post-process specific BlendableOutputAlpha option.
				if (!Owner.IsPostProcessMaterialOutputingAlpha())
				{
					Owner.BlendMode = BLEND_Opaque;
				}
				}
			else if (SubstrateMaterialInfo.HasOnlyShadingModel(SSM_UI))
			{
				Owner.MaterialDomain = EMaterialDomain::MD_UI;
				Owner.ShadingModel = MSM_Unlit;
			}
			else if (SubstrateMaterialInfo.HasShadingModel(SSM_Decal))
			{
				// Decal can have multiple shading model
				Owner.MaterialDomain = EMaterialDomain::MD_DeferredDecal;
				Owner.ShadingModel = MSM_DefaultLit;

				if (!(IsTranslucentOnlyBlendMode(Owner.BlendMode) || Owner.BlendMode == BLEND_AlphaComposite || IsModulateBlendMode(Owner.BlendMode)))
				{
					Owner.BlendMode = BLEND_TranslucentGreyTransmittance;
				}
			}

			// Also update the ShadingModels for remaining pipeline operation
			Owner.ShadingModels.AddShadingModel(Owner.ShadingModel);
		}

		FMaterialInterfaceEngineData& EngineData = Owner.GetPartial<FMaterialInterfaceEngineData>();

		// Now, reset the subsurface profile (in case it has been removed from any slab before) and set it only if needed.
		EngineData.SubsurfaceProfile = nullptr;
		if ((SubstrateMaterialInfo.HasShadingModel(SSM_Eye) || SubstrateMaterialInfo.HasShadingModel(SSM_SubsurfaceProfile)) && SubstrateMaterialInfo.CountSubsurfaceProfiles() > 0)
		{
			EngineData.SubsurfaceProfile = SubstrateMaterialInfo.GetSubsurfaceProfile(0);
		}

		// Set subsurface profiles if any
		EngineData.SubsurfaceProfiles.SetNum(SubstrateMaterialInfo.CountSubsurfaceProfiles());
		for (int32 It = 0, Count = SubstrateMaterialInfo.CountSubsurfaceProfiles(); It < Count; ++It)
		{
			EngineData.SubsurfaceProfiles[It] = SubstrateMaterialInfo.GetSubsurfaceProfile(It);
		}

		// Set specular profile if any
		EngineData.SpecularProfiles.SetNum(SubstrateMaterialInfo.CountSpecularProfiles());
		for (int32 It = 0, Count = SubstrateMaterialInfo.CountSpecularProfiles(); It < Count; ++It)
		{
			EngineData.SpecularProfiles[It] = SubstrateMaterialInfo.GetSpecularProfile(It);
		}

		// Set Toon profile if any
		EngineData.ToonProfiles.SetNum(SubstrateMaterialInfo.CountToonProfiles());
		for (int32 It = 0, Count = SubstrateMaterialInfo.CountToonProfiles(); It < Count; ++It)
		{
			const FSubstrateMaterialInfo::FDefaultToonProfileEntry* Entry = SubstrateMaterialInfo.GetToonProfile(It);
			EngineData.ToonProfiles[It].ToonProfile = Entry->ToonProfile;
			EngineData.ToonProfiles[It].ParameterName = Entry->ParameterName;
		}
	}
	// If using shading model from material expression, go through the expressions and look for the ShadingModel expression to figure out what shading models need to be supported in this material.
	// This might not be the same as what is actually compiled in to the shader, since there might be feature switches, static switches etc. that skip certain shading models.
	else if (Owner.ShadingModel == MSM_FromMaterialExpression)
	{
		TArray<UMaterialExpressionShadingModel*> ShadingModelExpressions;
		Owner.GetPartial<FMaterialBuildEngineData>().GetAllExpressionsInMaterialAndFunctionsOfType(ShadingModelExpressions);

		Owner.ShadingModel = MSM_FromMaterialExpression;

		for (UMaterialExpressionShadingModel* MatExpr : ShadingModelExpressions)
		{
			// Ensure the Shading model is valid
			if (MatExpr->ShadingModel < MSM_NUM)
			{
				Owner.ShadingModels.AddShadingModel(MatExpr->ShadingModel);
			}
		}

		// If no expressions have been found, set a default
		if (!Owner.ShadingModels.IsValid())
		{
			Owner.ShadingModels.AddShadingModel(MSM_DefaultLit);
		}
	}
	else 
	{
		// If a shading model has been selected directly for the material, set it here
		Owner.ShadingModels.AddShadingModel(Owner.ShadingModel);
	}

	// Build a string with all the shading models on this material. Used to display the used shading models in this material
	auto ShadingModelToStringLambda = 
	[](EMaterialShadingModel InShadingModel) -> FString
	{ 
		return StaticEnum<EMaterialShadingModel>()->GetDisplayNameTextByValue(InShadingModel).ToString();
	};
	Owner.GetPartial<FMaterialBuildData>().UsedShadingModels = GetShadingModelFieldString(Owner.ShadingModels, FShadingModelToStringDelegate::CreateLambda(ShadingModelToStringLambda), " | ");
}

void FMaterialBuildEngineFixups::UpdateSubstratePropertyConnectedMask(UMaterialEditorOnlyData* EditorOnly, FMaterialCachedExpressionData* CachedExpressionData)
{
	UpdatePropertyConnectedMask(GetSubstrateMaterialInfo(EditorOnly), CachedExpressionData);
}

bool FMaterialBuildEngineFixups::CanEditChange(const UMaterial& Material, const FProperty* InProperty)
{
	if (InProperty)
	{
		const UMaterialEditorOnlyData* EditorOnly = Material.GetEditorOnlyData();
		FString PropertyName = InProperty->GetName();
		const bool bSubstrateEnabled = Substrate::IsSubstrateEnabled();
		const bool bFrontMaterialConnected = EditorOnly->FrontMaterial.IsConnected();
		const bool bSubstrateHiddenMaterialAssetConversion = bSubstrateEnabled && Substrate::IsHiddenMaterialAssetConversionEnabled() && !bFrontMaterialConnected;

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, MaterialDomain))
		{
			// Material domain is no longer tweakable with Substrate. It is instead derived from the graph.
			return !bSubstrateEnabled || bSubstrateHiddenMaterialAssetConversion;
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(FMaterialEngineProperties, PhysMaterial) || PropertyName == GET_MEMBER_NAME_STRING_CHECKED(FMaterialEngineProperties, PhysMaterialMask))
		{
			return Material.MaterialDomain == MD_Surface;
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, OpacityMaskClipValue) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, DitherOpacityMask)
			)
		{
			return IsMaskedBlendMode(Material.BlendMode) ||
			Material.bCastDynamicShadowAsMasked ||
			Material.IsTranslucencyWritingCustomDepth() ||
			Material.IsTranslucencyWritingVelocity();
		}

		if ( PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bCastDynamicShadowAsMasked) )
		{
			return IsTranslucentOnlyBlendMode(Material.BlendMode);
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, MaterialDecalResponse))
		{
			static auto* CVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.DBuffer"));
			static auto* CVarMobile = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.Mobile.DBuffer"));

			return Material.MaterialDomain == MD_Surface && (CVar->GetValueOnGameThread() > 0 || CVarMobile->GetValueOnGameThread() > 0);
		}		

		if(Material.MaterialDomain == MD_PostProcess)
		{
			// some settings don't make sense for postprocess materials

			if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bTangentSpaceNormal) ||
				PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bDisableDepthTest) ||
				PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bUseMaterialAttributes)
				)
			{
				return false;
			}
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bFullyRough) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bNormalCurvatureToRoughness) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TwoSided) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bUseLightmapDirectionality) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bUseHQForwardReflections) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bForwardBlendsSkyLightCubemaps) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bUsePlanarForwardReflections)
			)
		{
			return Material.MaterialDomain == MD_Surface;
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, BlendableLocation) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, BlendablePriority) || 
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, BlendableOutputAlpha) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bDisablePreExposureScale) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bIsBlendable) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bEnableStencilTest) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, StencilCompare) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, StencilRefValue) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, NeuralProfileId) ||
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bUsedWithNeuralNetworks)
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
			)
		{
			return Material.MaterialDomain == MD_PostProcess;
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, UserSceneTexture) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, UserTextureDivisor) ||
			PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, ResolutionRelativeToInput))
		{
			// "Replacing Tonemapper" blendable location doesn't support a UserSceneTexture output
			return Material.MaterialDomain == MD_PostProcess && Material.BlendableLocation != BL_ReplacingTonemapper;
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, BlendMode))
		{
			if (bSubstrateEnabled && bFrontMaterialConnected)
			{
				return ((Material.MaterialDomain != MD_PostProcess && Material.MaterialDomain != MD_LightFunction && Material.MaterialDomain != MD_Volume) || Material.IsPostProcessMaterialOutputingAlpha());
			}
			else
			{
				return (Material.MaterialDomain == MD_DeferredDecal || Material.MaterialDomain == MD_Surface || Material.MaterialDomain == MD_Volume || Material.MaterialDomain == MD_UI || Material.IsPostProcessMaterialOutputingAlpha());
			}
		}
	
		if (PropertyName == TEXT("ShadingModel"))
		{
			// Volume can also use the unlit mode for emissive only volumetric effect (also overridable on material instance)
			return (!bSubstrateEnabled || bSubstrateHiddenMaterialAssetConversion) && (Material.MaterialDomain == MD_Surface || Material.MaterialDomain == MD_Volume);
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bIsThinSurface))
		{
			return bSubstrateEnabled && Material.MaterialDomain == MD_Surface;
		}

		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bUsedWithStaticMesh))
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
		{
			// Don't bother to allow changes on Volume, it has shaders mixed into LocalVertexFactory which are needed.
			// Deferred decal materials draw projected decals with their own vertex factory, and only need this usage when applied to meshes.
			return Material.MaterialDomain == MD_Surface || Material.MaterialDomain == MD_DeferredDecal || Material.MaterialDomain == MD_UI || Material.MaterialDomain == MD_PostProcess || Material.MaterialDomain == MD_LightFunction;
		}
		else if (FCString::Strncmp(*PropertyName, TEXT("bUsedWith"), 9) == 0)
		{
			return Material.MaterialDomain == MD_DeferredDecal || Material.MaterialDomain == MD_Surface || Material.MaterialDomain == MD_Volume;
		}
		else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bUsesDistortion))
		{
			return Material.MaterialDomain == MD_DeferredDecal || Material.MaterialDomain == MD_Surface;
		}
		else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, RefractionDepthBias))
		{
			return EditorOnly->Refraction.IsConnected();
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, RefractionCoverageMode))
		{
			return bSubstrateEnabled && !bSubstrateHiddenMaterialAssetConversion;
		}

		// Not gated on the blend mode: material instances can override an opaque parent's blend mode to translucent, and
		// the OIT weights only live on the parent.
		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, OITWeights))
		{
			return Material.MaterialDomain != MD_DeferredDecal;
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bHasPixelAnimation))
		{
			return Material.MaterialDomain == MD_Surface && IsOpaqueOrMaskedBlendMode(Material.BlendMode);
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucencyPass)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bEnableResponsiveAA)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bScreenSpaceReflections)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bContactShadows)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bDisableDepthTest)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bUseTranslucencyVertexFog)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bComputeFogPerPixel)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bOutputTranslucentVelocity)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bIsTranslucencyVelocityFromDepth))
		{
			return Material.MaterialDomain != MD_DeferredDecal && IsTranslucentBlendMode(Material.BlendMode);
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bApplyCloudFogging))
		{
			const bool bApplyFogging = Material.bUseTranslucencyVertexFog;
			return bApplyFogging && Material.MaterialDomain != MD_DeferredDecal && IsTranslucentBlendMode(Material.BlendMode);
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, bIsSky))
		{
			return (!bSubstrateEnabled && (Material.MaterialDomain != MD_DeferredDecal && Material.GetShadingModels().IsUnlit() && !IsTranslucentBlendMode(Material.BlendMode)))
				|| (bSubstrateEnabled && (Material.MaterialDomain != MD_DeferredDecal && !IsTranslucentBlendMode(Material.BlendMode)));
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucencyLightingMode)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucencyDirectionalLightingIntensity)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucentShadowDensityScale)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucentSelfShadowDensityScale)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucentSelfShadowSecondDensityScale)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucentSelfShadowSecondOpacity)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucentBackscatteringExponent)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucentMultipleScatteringExtinction)
			|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterial, TranslucentShadowStartOffset))
		{
			return (!bSubstrateEnabled && (Material.MaterialDomain != MD_DeferredDecal && IsTranslucentBlendMode(Material.BlendMode) && Material.GetShadingModels().IsLit()))
				|| (bSubstrateEnabled && (Material.MaterialDomain != MD_DeferredDecal && IsTranslucentBlendMode(Material.BlendMode)));
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(FMaterialInterfaceEngineData, SubsurfaceProfile))
		{
			return Material.MaterialDomain == MD_Surface && UseSubsurfaceProfile(Material.GetShadingModels()) && IsOpaqueOrMaskedBlendMode(Material.BlendMode);
		}

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(FLightmassMaterialInterfaceSettings, bCastShadowAsMasked))
		{
			return !IsOpaqueBlendMode(Material.BlendMode) && Material.BlendMode != BLEND_Modulate;
		}
	}

	return true;
}

bool FMaterialBuildEngineFixups::ShouldForcePlanePreview(UMaterialInterface& MaterialInterface)
{
	UMaterial* BaseMaterial = Cast<UMaterial>(&MaterialInterface);
	if (!BaseMaterial)
	{
		return MaterialInterface.bShouldForcePlanePreview;
	}
	UMaterial& Material = *BaseMaterial;

	bool bUserModifiedShape = false;
	if (GetEditorMiscProvider())
	{
		bUserModifiedShape = GetEditorMiscProvider()->GetThumbnailInfoUserModifiedShape(Material.GetPartial<FMaterialInterfaceBuildData>().ThumbnailInfo.Get());
	}
	// UI and particle sprite material thumbnails always get a 2D plane centered at the camera which is a better representation of the what the material will look like
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const bool bUsedWithNiagara = Material.bUsedWithNiagaraSprites || Material.bUsedWithNiagaraRibbons || Material.bUsedWithNiagaraMeshParticles;
	return MaterialInterface.bShouldForcePlanePreview || Material.IsUIMaterial() || (Material.bUsedWithParticleSprites && !bUserModifiedShape) || (bUsedWithNiagara && !bUserModifiedShape);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

bool FMaterialBuildEngineFixups::IsRefractionPinPluggedIn(UMaterial& Material, const UMaterialEditorOnlyData* EditorOnly)
{
	// The refraction input and the Make Material Attributes nodes, which MaterialBuild checks, through every function and layer.
	if (UE::MaterialBuild::IsRefractionPinPluggedIn(*EditorOnly, [&Material](TFunctionRef<bool(UMaterialExpression*)> Predicate)
		{
			Material.GetPartial<FMaterialBuildEngineData>().ForEachExpressionInMaterialAndFunctions(Predicate);
		}))
	{
		return true;
	}

	// check the Set Material Attributes nodes, also those in layers, for refraction as well
	if (EditorOnly->MaterialAttributes.Expression)
	{
		// The node that possibly sets the refraction attribute can be anywhere in the sub-graph that eventually connects
		// to the material output expression. It however does not check if the node is really connected to the graph so it can be over conservative.
		TArray<UMaterialExpressionSetMaterialAttributes*> SetMaterialAttributesExpressions;
		Material.GetPartial<FMaterialBuildEngineData>().GetAllExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSetMaterialAttributes>(SetMaterialAttributesExpressions);
		for (UMaterialExpressionSetMaterialAttributes* SetMaterialAttributesExpression : SetMaterialAttributesExpressions)
		{
			for (int32 InputIndex = 0; InputIndex < SetMaterialAttributesExpression->Inputs.Num(); InputIndex++)
			{
				FName InputName = SetMaterialAttributesExpression->GetInputName(InputIndex);
				if (InputName == TEXT("Refraction"))
				{
					return true;
				}
			}
		}
	}

	return false;
}

bool FMaterialBuildEngineFixups::UpdateParameterSets(UMaterialInstance& Instance, UMaterial* ParentMaterial)
{
	UMaterialInstanceEditorOnlyData* EditorOnly = Instance.GetEditorOnlyData();
	bool bDirty = false;

	// Scalar parameters
	bDirty = UpdateParameterSet<FScalarParameterValue, UMaterialExpressionScalarParameter>(Instance.ScalarParameterValues, ParentMaterial) || bDirty;

	// Vector parameters
	bDirty = UpdateParameterSet<FVectorParameterValue, UMaterialExpressionVectorParameter>(Instance.VectorParameterValues, ParentMaterial) || bDirty;

	// Double Vector parameters
	bDirty = UpdateParameterSet<FDoubleVectorParameterValue, UMaterialExpressionDoubleVectorParameter>(Instance.DoubleVectorParameterValues, ParentMaterial) || bDirty;

	// Texture parameters
	bDirty = UpdateParameterSet<FTextureParameterValue, UMaterialExpressionTextureSampleParameter>(Instance.TextureParameterValues, ParentMaterial) || bDirty;

	// Texture Collection parameters
	bDirty = UpdateParameterSet<FTextureCollectionParameterValue, UMaterialExpressionTextureCollectionParameter>(Instance.TextureCollectionParameterValues, ParentMaterial) || bDirty;

	// Parameter Collection parameters
	bDirty = UpdateParameterSet<FParameterCollectionParameterValue, UMaterialExpressionCollectionParameter>(Instance.ParameterCollectionParameterValues, ParentMaterial) || bDirty;

	// Runtime Virtual Texture parameters
	bDirty = UpdateParameterSet<FRuntimeVirtualTextureParameterValue, UMaterialExpressionRuntimeVirtualTextureSampleParameter>(Instance.RuntimeVirtualTextureParameterValues, ParentMaterial) || bDirty;

	// Sparse Volume Texture parameters
	bDirty = UpdateParameterSet<FSparseVolumeTextureParameterValue, UMaterialExpressionSparseVolumeTextureSampleParameter>(Instance.SparseVolumeTextureParameterValues, ParentMaterial) || bDirty;

	// Toon Profile parameters
	bDirty = UpdateParameterSet<FToonProfileParameterValue, UMaterialExpressionSubstrateToonProfileParameter>(Instance.ToonProfileParameterValues, ParentMaterial) || bDirty;

	// Material cache field parameters
	bDirty = UpdateParameterSet<FMaterialCacheFieldParameterValue, UMaterialExpressionMaterialCacheFieldParameter>(Instance.MaterialCacheFieldParameterValues, ParentMaterial) || bDirty;

	// Font parameters
	bDirty = UpdateParameterSet<FFontParameterValue, UMaterialExpressionFontSampleParameter>(Instance.FontParameterValues, ParentMaterial) || bDirty;

	// Static switch parameters
	bDirty = UpdateParameterSet<FStaticSwitchParameter, UMaterialExpressionStaticBoolParameter>(Instance.StaticParametersRuntime.StaticSwitchParameters, ParentMaterial) || bDirty;

	// Static component mask parameters
	bDirty = UpdateParameterSet<FStaticComponentMaskParameter, UMaterialExpressionStaticComponentMaskParameter>(EditorOnly->StaticParameters.StaticComponentMaskParameters, ParentMaterial) || bDirty;

	return bDirty;
}

#endif // WITH_EDITOR

} // namespace UE::Materials::Private
