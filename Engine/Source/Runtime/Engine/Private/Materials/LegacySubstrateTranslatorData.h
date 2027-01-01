// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "CoreMinimal.h"
#include "Materials/SubstrateTranslatorDataInterface.h"
#include "SubstrateTranslatorCommon.h"

class FMaterialCompiler;
class UMaterialExpression;

namespace Substrate
{

/**
* The Substrate data of the legacy translator. It builds the Substrate tree of each compilation context by crawling the
* material expressions (ProcessSubstrateTreeAndTopology), which register their operators through
* FSubstrateTranslatorDataInterface. The translator then compiles the expressions of the tree once per path leading to them.
**/
struct FLegacySubstrateTranslatorData final : public FSubstrateTranslatorData, public FSubstrateTranslatorDataInterface
{
	/** The compilation context the expressions are crawled or compiled for. */
	ESubstrateCompilationContext CurrentSubstrateCompilationContext = ESubstrateCompilationContext::SCC_Default;

	int32 FullySimplifiedSubstrateFrontMaterialCodeChunk = INDEX_NONE;
	FString FullySimplifiedSubstrateFrontMaterialTranslatedCodeChunkDefinitions;
	FString FullySimplifiedSubstrateFrontMaterialTranslatedCodeChunks;

	/** Compiler is the translator that owns this data. */
	void Initialize(UMaterialInterface* MaterialInterface, FMaterialCompilationOutput& MaterialCompilationOutput, FMaterialCompiler& Compiler);

	/** Initializes the material (see InitializeMaterial), then builds the Substrate tree of every compilation context from its expressions. */
	void ProcessSubstrateTreeAndTopology(const FMaterialShadingModelField& MaterialShadingModels, UMaterialExpression* ExpressionToPreview, bool& bDoClearFunctionStack, int32 ExpressionPreviewOutputIndex = 0);

	void GeneratePixelInputInitializerHLSLCode(FString& OutHLSLCode);

	virtual void Errorf(const FString& Format) override;

	virtual FMaterialShadingModelField GetMaterialShadingModels() override;

	virtual FGuid SubstrateTreeStackGetPathUniqueId() override;
	virtual FGuid SubstrateTreeStackGetParentPathUniqueId() override;
	virtual bool GetSubstrateTreeOutOfStackDepthOccurred() override;

	virtual int32 SubstrateThicknessStackGetThicknessIndex() override;
	virtual int32 SubstrateThicknessStackPush(UMaterialExpression* Expression, FScalarMaterialInput* Input) override;
	virtual int32 SubstrateThicknessStackPush(UMaterialExpression* Expression, FExpressionInput* Input) override;
	virtual void SubstrateThicknessStackPop() override;
	virtual FSubstrateThicknessExpression* SubstrateThicknessStackGetExpression(int32 Index) override;

	virtual FGuid SubstrateTreeStackPush(UMaterialExpression* Expression, uint32 InputIndex) override;
	virtual void SubstrateTreeStackPop() override;

	virtual FSubstrateOperator& SubstrateCompilationRegisterOperator(int32 OperatorType, FGuid SubstrateExpressionGuid, FGuid ChildMaterialExpressionGuid, UMaterialExpression* Parent, FGuid SubstrateParentExpressionGuid, bool bUseParameterBlending = false) override;
	virtual FSubstrateOperator& SubstrateGetDefaultBSDFOperator(FGuid MaterialExpressionGuid, UMaterialExpression* Parent) override;
	virtual FSubstrateOperator& SubstrateCompilationGetOperator(FGuid SubstrateExpressionGuid) override;
	virtual FSubstrateOperator* SubstrateCompilationGetOperatorFromIndex(int32 OperatorIndex) override;

	virtual FMaterialCompiler* GetCompilerLegacy() override;

	virtual void PushFunction(class FMaterialFunctionCompileState* FunctionState) override;
	virtual void PopFunction() override;

private:

	/** What the crawl of the expressions tracks for one compilation context. */
	struct FCrawlState
	{
		FCrawlState();

		/** The operator registered for each path of the Substrate tree. */
		TMap<FGuid, int32> ExpressionToOperatorIndex;

		/** Stack of unique id for each node of the Substrate tree
		* This is transient and updated on the fly in the exact same way when parsing node for
		*  1- SubstrateGenerateMaterialTopologyTree: generating a picture of the Substrate material tree for code generation and simplifications.
		*  2- CompilePropertyAndSetMaterialProperty(MP_ShadingModel): compiling the code with some features enabled/disabled and accounting for tree simplification decided beforehand.
		* It is not valid to use that information outside of those functions.
		*/
		TArray<FGuid> NodeIdentifierStack;

		/**
		* This can be used to know if the Substrate tree we are trying to build is too deep and we should stop the compilation.
		* True means that we have likely encountered node re-entry leading to cyclic graph we cannot handle and compile internally: we must fail the compilation.
		*/
		bool bTreeOutOfStackDepthOccurred = false;

		/** Stack of thickness input used for propagating thickness information from root node and vertical operation
		* This is transient and updated when calling SubstrateGenerateMaterialTopologyTree. The information is then stored into the FSubstrateOperator
		*/
		TArray<int32> ThicknessStack;
		TArray<FSubstrateThicknessExpression> ThicknessIndexToExpressionInput;
	};

	FCrawlState& GetCrawlState() { return CrawlStates[CurrentSubstrateCompilationContext]; }

	/** Sets the compilation context the expressions are crawled for, and empties what an earlier crawl left in it. */
	FSubstrateCompilationContext& BeginCrawl(ESubstrateCompilationContext CompilationContext);

	FCrawlState CrawlStates[ESubstrateCompilationContext::SCC_MAX];

	/** Operator handed back when a lookup fails. Callers write through the returned reference, so it belongs to this
	* translation rather than being a shared static, and it is reset on every use so a failed lookup never reads state
	* left by an earlier one.
	*/
	FSubstrateOperator& GetOperatorOnError();

	/** Scratch operator returned by GetOperatorOnError. */
	FSubstrateOperator OperatorOnError;

	FMaterialCompiler* Compiler = nullptr;
};

} // namespace Substrate

#endif // WITH_EDITOR
