// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "LegacySubstrateTranslatorData.h"
#include "Engine/EngineTypes.h"
#include "MaterialCompiler.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Misc/SecureHash.h"
#include "SubstrateMaterial.h"
#if WITH_EDITORONLY_DATA
#include "Materials/MaterialBuildData.h"
#endif

namespace Substrate
{

FLegacySubstrateTranslatorData::FCrawlState::FCrawlState()
{
	ExpressionToOperatorIndex.Reserve(SUBSTRATE_MAX_COMPILER_REGISTERED_OPERATOR_COUNT);

	// Default value used as the root of the tree for the first path (when a node parent==nullptr).
	NodeIdentifierStack.Push(FGuid(0x7AEE, 0xBAD, 0xDEAD, 0xBEEF));
}

FSubstrateCompilationContext& FLegacySubstrateTranslatorData::BeginCrawl(ESubstrateCompilationContext CompilationContext)
{
	// This is needed because SubstrateGenerateMaterialTopologyTree will call some compiler context though material expressions.
	CurrentSubstrateCompilationContext = CompilationContext;

	CrawlStates[CompilationContext] = FCrawlState();
	SubstrateCompilationContext[CompilationContext] = FSubstrateCompilationContext(CompilationContext);
	return SubstrateCompilationContext[CompilationContext];
}

void FLegacySubstrateTranslatorData::Initialize(UMaterialInterface* InMaterialInterface, FMaterialCompilationOutput& InMaterialCompilationOutput, FMaterialCompiler& InCompiler)
{
	Compiler = &InCompiler;
	FSubstrateTranslatorData::Initialize(InMaterialInterface, InMaterialCompilationOutput, InCompiler.GetShaderPlatform(), InCompiler.GetQualityLevel());
}

void FLegacySubstrateTranslatorData::Errorf(const FString& Format)
{
	Compiler->Errorf(*Format);
}

FMaterialShadingModelField FLegacySubstrateTranslatorData::GetMaterialShadingModels()
{
	return MaterialShadingModels;
}

void FLegacySubstrateTranslatorData::ProcessSubstrateTreeAndTopology(const FMaterialShadingModelField& InMaterialShadingModels, UMaterialExpression* ExpressionToPreview, bool& bDoClearFunctionStack, int32 ExpressionPreviewOutputIndex)
{
	const bool bExpressionToPreviewIsSubstrate = ExpressionToPreview && ExpressionToPreview->IsResultSubstrateMaterial(ExpressionPreviewOutputIndex, {});
	const int32 FrontMaterialOutputIndex = InitializeMaterial(InMaterialShadingModels, ExpressionToPreview, bExpressionToPreviewIsSubstrate, ExpressionPreviewOutputIndex);

	if (bMaterialUsesRootNodeToSubstrateHiddenConversion)
	{
		UMaterial* BaseMaterial = GetMaterialInterface() ? GetMaterialInterface()->GetMaterial() : nullptr;
		UMaterialEditorOnlyData* EditorOnlyData = BaseMaterial ? BaseMaterial->GetEditorOnlyData() : nullptr;

		for (uint32 SubstrateCompilationContextIndex = 0; SubstrateCompilationContextIndex < ESubstrateCompilationContext::SCC_MAX; ++SubstrateCompilationContextIndex)
		{
			FSubstrateCompilationContext& SubstrateCtx = BeginCrawl(ESubstrateCompilationContext(SubstrateCompilationContextIndex));

			if (EditorOnlyData)
			{
				FGuid RootNodeConversionGUID = FGuid(0, 1, 2, 3); // This dummy GUID is the root node.
				bSubstrateWritesEmissive |= EditorOnlyData->EmissiveColor.IsConnected();
				bSubstrateWritesAmbientOcclusion |= EditorOnlyData->AmbientOcclusion.IsConnected();

				FExpressionInput* SurfaceThickness = nullptr;

				SubstrateThicknessStackPush(nullptr, SurfaceThickness);

				if (BaseMaterial && BaseMaterial->bUseMaterialAttributes)
				{
					UMaterialExpressionSubstrateConvertMaterialAttributes::SubstrateGenerateMaterialTopologyTreeCommon(
						*this, RootNodeConversionGUID, nullptr /*Parent*/, 0,
						BaseMaterial ? FMaterialAttributeDefinitionMap::GetConnectedMaterialAttributesBitmask(BaseMaterial->GetPartial<FMaterialBuildData>().GetExpressions()) : 0,
						EditorOnlyData->ShadingModelFromMaterialExpression.IsConnected(),
						// Connected attributes always carry an emissive color, the default one when no expression sets it.
						EditorOnlyData->MaterialAttributes.IsConnected());
				}
				else if (BaseMaterial &&  (BaseMaterial->MaterialDomain == MD_Surface || BaseMaterial->MaterialDomain == MD_RuntimeVirtualTexture || BaseMaterial->MaterialDomain == MD_DeferredDecal) && EditorOnlyData)
				{
					FSubstrateOperator* Op = UMaterialExpressionSubstrateShadingModels::SubstrateGenerateMaterialTopologyTreeCommon(
						*this, RootNodeConversionGUID, nullptr /*Parent*/, 0,
						EditorOnlyData->EmissiveColor,
						EditorOnlyData->Anisotropy,
						*GetClearCoatNormal(),
						*GetCustomTangent(),
						EditorOnlyData->ShadingModelFromMaterialExpression);

					if (BaseMaterial && BaseMaterial->MaterialDomain == MD_DeferredDecal)
					{
						// We notify that this is for decal using this usage flag.
						// Otherwise, we do not need to do anything else, the ConvertToDecal node is only here to enforce parameter blending.
						// This in order to get a signle BSDF as input to convert as a decal.
						Op->SubUsage |= SUBSTRATE_OPERATOR_SUBUSAGE_DECAL;
					}
				}
				else if (BaseMaterial && BaseMaterial->MaterialDomain == MD_Volume && EditorOnlyData)
				{
					UMaterialExpressionSubstrateVolumetricFogCloudBSDF::SubstrateGenerateMaterialTopologyTreeCommon(
						*this, RootNodeConversionGUID, nullptr /*Parent*/, 0,
						EditorOnlyData->EmissiveColor,
						EditorOnlyData->AmbientOcclusion);
				}
				else if (BaseMaterial && BaseMaterial->MaterialDomain == MD_LightFunction && EditorOnlyData)
				{
					UMaterialExpressionSubstrateLightFunction::SubstrateGenerateMaterialTopologyTreeCommon(
						*this, RootNodeConversionGUID, nullptr /*Parent*/, 0);
				}
				else if (BaseMaterial && BaseMaterial->MaterialDomain == MD_PostProcess && EditorOnlyData)
				{
					UMaterialExpressionSubstratePostProcess::SubstrateGenerateMaterialTopologyTreeCommon(
						*this, RootNodeConversionGUID, nullptr /*Parent*/, 0);
				}
				else if (BaseMaterial && BaseMaterial->MaterialDomain == MD_UI && EditorOnlyData)
				{
					UMaterialExpressionSubstrateUI::SubstrateGenerateMaterialTopologyTreeCommon(
						*this, RootNodeConversionGUID, nullptr /*Parent*/, 0);
				}

				SubstrateThicknessStackPop();

				check(GetCrawlState().ThicknessStack.Num() == 0);

				if (GetCrawlState().bTreeOutOfStackDepthOccurred)
				{
					Errorf(FString::Printf(TEXT(" %s [%s]: Substrate - Cyclic graph detected when we only support acyclic graph."), *GetAssetName(), *GetAssetPath()));
					return;
				}
				if (!SubstrateCtx.SubstrateGenerateDerivedMaterialOperatorData(*this))
				{
					Errorf(FString::Printf(TEXT("Substrate material errors encountered.")));
					return;
				}
			}

		}
		CurrentSubstrateCompilationContext = ESubstrateCompilationContext::SCC_Default;
	}
	else if (bSubstrateEnabled && FrontMaterialExpr)
	{
		for (uint32 SubstrateCompilationContextIndex = 0; SubstrateCompilationContextIndex < ESubstrateCompilationContext::SCC_MAX; ++SubstrateCompilationContextIndex)
		{
			FSubstrateCompilationContext& SubstrateCtx = BeginCrawl(ESubstrateCompilationContext(SubstrateCompilationContextIndex));

			UMaterial* Material = GetMaterialInterface() ? GetMaterialInterface()->GetMaterial() : nullptr;
			FScalarMaterialInput* SurfaceThickness = Material && Material->IsThinSurface() ? &Material->GetEditorOnlyData()->SurfaceThickness : nullptr;

			SubstrateThicknessStackPush(nullptr, SurfaceThickness);

			FrontMaterialExpr->SubstrateGenerateMaterialTopologyTree(*this, nullptr, FrontMaterialOutputIndex);
			SubstrateThicknessStackPop();

			check(GetCrawlState().ThicknessStack.Num() == 0);

			if (GetCrawlState().bTreeOutOfStackDepthOccurred)
			{
				Errorf(FString::Printf(TEXT(" %s [%s]: Substrate - Cyclic graph detected when we only support acyclic graph."), *GetAssetName(), *GetAssetPath()));
				return;
			}
			if (!SubstrateCtx.SubstrateGenerateDerivedMaterialOperatorData(*this))
			{
				Errorf(FString::Printf(TEXT("Substrate material errors encountered.")));
				return;
			}

			bSubstrateWritesEmissive |= SubstrateCtx.bSubstrateWritesEmissive;
			bSubstrateWritesAmbientOcclusion |= SubstrateCtx.bSubstrateWritesAmbientOcclusion;
		}
		CurrentSubstrateCompilationContext = ESubstrateCompilationContext::SCC_Default;

		bDoClearFunctionStack = true;
	}
}

void FLegacySubstrateTranslatorData::GeneratePixelInputInitializerHLSLCode(FString& OutHLSLCode)
{
	if (!FullySimplifiedSubstrateFrontMaterialTranslatedCodeChunks.IsEmpty())
	{
		OutHLSLCode += FString::Printf(TEXT("\t#if SUBSTRATE_USE_FULLYSIMPLIFIED_MATERIAL == 1\n"));
		OutHLSLCode += FString::Printf(TEXT("\tPixelMaterialInputs.FullySimplifiedFrontMaterial = %s;\n"), *FullySimplifiedSubstrateFrontMaterialTranslatedCodeChunks);
		OutHLSLCode += FString::Printf(TEXT("\t#endif\n"));
	}
}

int32 FLegacySubstrateTranslatorData::SubstrateThicknessStackGetThicknessIndex()
{
	return GetCrawlState().ThicknessStack.Top();
}

FGuid FLegacySubstrateTranslatorData::SubstrateTreeStackGetPathUniqueId()
{
	return GetCrawlState().NodeIdentifierStack.Top();
}

FGuid FLegacySubstrateTranslatorData::SubstrateTreeStackGetParentPathUniqueId()
{
	const FCrawlState& CrawlState = GetCrawlState();
	if (CrawlState.NodeIdentifierStack.Num() < 2)
	{
		// return some default when Substrate tree stack unique guid cannot be found
		FGuid NullParent;
		return NullParent;
	}
	return CrawlState.NodeIdentifierStack.Last(1);
}

bool FLegacySubstrateTranslatorData::GetSubstrateTreeOutOfStackDepthOccurred()
{
	return GetCrawlState().bTreeOutOfStackDepthOccurred;
}

FSubstrateOperator& FLegacySubstrateTranslatorData::SubstrateCompilationRegisterOperator(int32 OperatorType, FGuid SubstrateExpressionGuid, FGuid ChildMaterialExpressionGuid, UMaterialExpression* Parent, FGuid SubstrateParentExpressionGuid, bool bUseParameterBlending)
{
	FSubstrateCompilationContext& SubstrateCtx = SubstrateCompilationContext[CurrentSubstrateCompilationContext];
	TMap<FGuid, int32>& ExpressionToOperatorIndex = GetCrawlState().ExpressionToOperatorIndex;

	if (OperatorType == SUBSTRATE_OPERATOR_BSDF_LEGACY)
	{
		// We register the fact that a legacy material conversion is used and register a simple BSDF
		bSubstrateUsesConversionFromLegacy = true;
		OperatorType = SUBSTRATE_OPERATOR_BSDF;
	}

	FSubstrateOperator& DefaultOperatorOnError = GetOperatorOnError();

	if (ExpressionToOperatorIndex.Find(SubstrateExpressionGuid))
	{
		// It is not possible to register/use a Substrate BSDF multiple times with this same exact graph path. (that would break the Substrate tree code generation)
		Errorf(FString::Printf(TEXT("Material %s: It is not possible to uses a Substrate BSDF (or any ouput of type SubstrateData) multiple times within a Substrate material topology with the same graph path GUID (asset: %s).\r\n"), *GetAssetName(), *GetAssetPath()));
		return DefaultOperatorOnError;
	}

	const uint32 NewOperatorIndex = ExpressionToOperatorIndex.Num();
	if (NewOperatorIndex >= SUBSTRATE_MAX_COMPILER_REGISTERED_OPERATOR_COUNT)
	{
		Errorf(FString::Printf(TEXT("Material %s have too many Substrate Operators: the compiler is failing (asset: %s).\r\n"), *GetAssetName(), *GetAssetPath()));
		return DefaultOperatorOnError;
	}

	int32* ParentOperatorIndex = ExpressionToOperatorIndex.Find(SubstrateParentExpressionGuid);
	if (Parent != nullptr && ParentOperatorIndex == nullptr)
	{
		Errorf(FString::Printf(TEXT("Material %s tries to register unknown operator parents (asset: %s).\r\n"), *GetAssetName(), *GetAssetPath()));
		return DefaultOperatorOnError;
	}

	ExpressionToOperatorIndex.Add(SubstrateExpressionGuid, NewOperatorIndex);

	FSubstrateOperator& NewOperator = SubstrateCtx.SubstrateMaterialExpressionRegisteredOperators.AddDefaulted_GetRef();

	NewOperator.OperatorType = OperatorType;
	NewOperator.bNodeRequestParameterBlending = bUseParameterBlending;
	NewOperator.Index = NewOperatorIndex;
	NewOperator.ParentIndex = ParentOperatorIndex != nullptr ? *ParentOperatorIndex : INDEX_NONE;
	NewOperator.LeftIndex = INDEX_NONE;
	NewOperator.RightIndex = INDEX_NONE;

	NewOperator.BSDFIndex = INDEX_NONE;	// Allocated later to be able to account for inline
	NewOperator.SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_NONE;

	NewOperator.MaxDistanceFromLeaves = 0;
	NewOperator.bIsBottom = false;
	NewOperator.bIsTop = false;
	NewOperator.MaterialExpressionGuid = ChildMaterialExpressionGuid;

	return NewOperator;
}

FSubstrateOperator& FLegacySubstrateTranslatorData::SubstrateGetDefaultBSDFOperator(FGuid MaterialExpressionGuid, UMaterialExpression* Parent)
{
	int32 NormalCodeChunk = Compiler->VertexNormal();
	const int32 NullTangentCodeChunk = INDEX_NONE;
	FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk, NullTangentCodeChunk);

	FSubstrateOperator& SlabOperator = SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTreeStackGetPathUniqueId(), MaterialExpressionGuid, Parent, SubstrateTreeStackGetParentPathUniqueId());
	SlabOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;
	SlabOperator.BSDFType = SUBSTRATE_BSDF_TYPE_SLAB;
	SlabOperator.ThicknessIndex = SubstrateThicknessStackGetThicknessIndex();

	return SlabOperator;
}

FSubstrateOperator& FLegacySubstrateTranslatorData::SubstrateCompilationGetOperator(FGuid SubstrateExpressionGuid)
{
	FSubstrateCompilationContext& SubstrateCtx = SubstrateCompilationContext[CurrentSubstrateCompilationContext];
	auto* OperatorIndex = GetCrawlState().ExpressionToOperatorIndex.Find(SubstrateExpressionGuid);
	if (!(OperatorIndex && *OperatorIndex >= 0 && *OperatorIndex < SUBSTRATE_MAX_COMPILER_REGISTERED_OPERATOR_COUNT))
	{
		return GetOperatorOnError();
	};
	return SubstrateCtx.SubstrateMaterialExpressionRegisteredOperators[*OperatorIndex];
}

FSubstrateOperator& FLegacySubstrateTranslatorData::GetOperatorOnError()
{
	OperatorOnError = FSubstrateOperator();
	return OperatorOnError;
}

FSubstrateOperator* FLegacySubstrateTranslatorData::SubstrateCompilationGetOperatorFromIndex(int32 OperatorIndex)
{
	FSubstrateCompilationContext& SubstrateCtx = SubstrateCompilationContext[CurrentSubstrateCompilationContext];
	int32 OperatorCount = GetCrawlState().ExpressionToOperatorIndex.Num();
	if (OperatorIndex < 0 || OperatorIndex >= OperatorCount)
	{
		Errorf(FString::Printf(TEXT("SubstrateCompilationGetOperatorFromIndex - OperatorIndex out of range %s (asset: %s).\r\n"), *GetAssetName(), *GetAssetPath()));
		return nullptr;
	};
	return &SubstrateCtx.SubstrateMaterialExpressionRegisteredOperators[OperatorIndex];
}

int32 FLegacySubstrateTranslatorData::SubstrateThicknessStackPush(UMaterialExpression* Expression, FScalarMaterialInput* Input)
{
	// If the input is actually not a constant, reroute it to the Expression overload to that the expression can be traced.
	if (Input && !Input->UseConstant)
	{
		return SubstrateThicknessStackPush(Expression, (FExpressionInput*)Input);
	}

	FCrawlState& CrawlState = GetCrawlState();
	int32 Index = CrawlState.ThicknessIndexToExpressionInput.Num();
	FSubstrateThicknessExpression& Entry = CrawlState.ThicknessIndexToExpressionInput.AddDefaulted_GetRef();
	Entry.MaterialInput = Input;
	CrawlState.ThicknessStack.Push(Index);
	return Index;
}

int32 FLegacySubstrateTranslatorData::SubstrateThicknessStackPush(UMaterialExpression* Expression, FExpressionInput* Input)
{
	FCrawlState& CrawlState = GetCrawlState();
	int32 Index = CrawlState.ThicknessIndexToExpressionInput.Num();
	FSubstrateThicknessExpression& Entry = CrawlState.ThicknessIndexToExpressionInput.AddDefaulted_GetRef();
	Entry.ExpressionInput = Input;
	CrawlState.ThicknessStack.Push(Index);
	return Index;
}

void FLegacySubstrateTranslatorData::SubstrateThicknessStackPop()
{
	FCrawlState& CrawlState = GetCrawlState();
	check(CrawlState.ThicknessStack.Num() >= 1);
	CrawlState.ThicknessStack.Pop();
}

FSubstrateTranslatorDataInterface::FSubstrateThicknessExpression* FLegacySubstrateTranslatorData::SubstrateThicknessStackGetExpression(int32 Index)
{
	FSubstrateThicknessExpression* ThicknessExpression = nullptr;
	FCrawlState& CrawlState = GetCrawlState();
	if (Index == INDEX_NONE || Index >= CrawlState.ThicknessIndexToExpressionInput.Num())
	{
		Errorf(*FString::Printf(TEXT(" SubstrateThichkness: %i could not be found)"), Index));
	}
	else
	{
		ThicknessExpression = &CrawlState.ThicknessIndexToExpressionInput[Index];
	}
	return ThicknessExpression;
}

FGuid FLegacySubstrateTranslatorData::SubstrateTreeStackPush(UMaterialExpression* Expression, uint32 InputIndex)
{
	FCrawlState& CrawlState = GetCrawlState();

	// Create an md5 hash for the parent, its input pin index and current node to represent the path.
	uint32 IntputHashBuffer[9];
	FGuid PreviousNodeGuid = SubstrateTreeStackGetPathUniqueId();
	FGuid NodeGuid = Expression->MaterialExpressionGuid;
	IntputHashBuffer[0] = PreviousNodeGuid.A;
	IntputHashBuffer[1] = PreviousNodeGuid.B;
	IntputHashBuffer[2] = PreviousNodeGuid.C;
	IntputHashBuffer[3] = PreviousNodeGuid.D;
	IntputHashBuffer[4] = InputIndex;
	IntputHashBuffer[5] = NodeGuid.A;
	IntputHashBuffer[6] = NodeGuid.B;
	IntputHashBuffer[7] = NodeGuid.C;
	IntputHashBuffer[8] = NodeGuid.D;

	uint32 OutputHashBuffer[]{ 0, 0, 0, 0 };
	FMD5 IdentifierStringHash;
	IdentifierStringHash.Update((uint8*)IntputHashBuffer, sizeof(IntputHashBuffer));
	IdentifierStringHash.Final((uint8*)&OutputHashBuffer);

	CrawlState.NodeIdentifierStack.Push(FGuid(OutputHashBuffer[0], OutputHashBuffer[1], OutputHashBuffer[2], OutputHashBuffer[3]));

	CrawlState.bTreeOutOfStackDepthOccurred = CrawlState.bTreeOutOfStackDepthOccurred || (CrawlState.NodeIdentifierStack.Num() > SUBSTRATE_TREE_MAX_DEPTH);

	return CrawlState.NodeIdentifierStack.Top();
}

void FLegacySubstrateTranslatorData::SubstrateTreeStackPop()
{
	FCrawlState& CrawlState = GetCrawlState();
	check(CrawlState.NodeIdentifierStack.Num() >= 2);// 2 because there must always be the root remaining.
	CrawlState.NodeIdentifierStack.Pop();
}

FMaterialCompiler* FLegacySubstrateTranslatorData::GetCompilerLegacy()
{
	return Compiler;
}

void FLegacySubstrateTranslatorData::PushFunction(FMaterialFunctionCompileState* FunctionState)
{
	Compiler->PushFunction(FunctionState);
}

void FLegacySubstrateTranslatorData::PopFunction()
{
	Compiler->PopFunction();
}

} // namespace Substrate

#endif // WITH_EDITOR
