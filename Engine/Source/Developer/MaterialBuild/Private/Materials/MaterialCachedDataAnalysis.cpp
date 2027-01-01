// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialCachedDataAnalysis.h"

#if WITH_EDITOR

#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Font.h"
#include "Engine/TextureCollection.h"
#include "Engine/ToonProfile.h"
#include "HAL/IConsoleManager.h"
#include "MaterialCache/MaterialCacheField.h"
#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialGrassDataProvider.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialLayersFunctions.h"
#include "Materials/MaterialParameterCollection.h"
#include "RenderAssetsLogs.h"
#include "ShaderCompilerCore.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "VT/RuntimeVirtualTexture.h"

namespace UE::MaterialBuild
{

namespace
{

bool GPedanticErrorChecksEnabled = false;
FAutoConsoleVariableRef CVarPedanticErrorChecksEnabled(
	TEXT("r.Material.PedanticErrorChecksEnabled"),
	GPedanticErrorChecksEnabled,
	TEXT("Enables material compilation pedantic error checking"));

bool TryAddParameter(
	FMaterialCachedExpressionData& CachedData,
	EMaterialParameterType Type,
	const FMaterialParameterInfo& ParameterInfo,
	const FMaterialCachedParameterEditorInfo& InEditorInfo,
	int32& OutIndex,
	TOptional<FMaterialCachedParameterEditorInfo>& OutPreviousEditorInfo)
{
	check(CachedData.EditorOnlyData);
	FMaterialCachedParameterEntry& Entry = CachedData.GetParameterTypeEntry(Type);
	FMaterialCachedParameterEditorEntry& EditorEntry = CachedData.EditorOnlyData->EditorEntries[(int32)Type];

	FSetElementId ElementId = Entry.ParameterInfoSet.FindId(ParameterInfo);
	OutIndex = INDEX_NONE;
	if (!ElementId.IsValidId())
	{
		ElementId = Entry.ParameterInfoSet.Add(ParameterInfo);
		OutIndex = ElementId.AsInteger();
		EditorEntry.EditorInfo.Insert(InEditorInfo, OutIndex);
		// should be valid as long as we don't ever remove elements from ParameterInfoSet
		check(Entry.ParameterInfoSet.Num() == EditorEntry.EditorInfo.Num());
		return true;
	}

	// Update any editor values that haven't been set yet
	// TODO still need to do this??
	OutIndex = ElementId.AsInteger();

	FMaterialCachedParameterEditorInfo& EditorInfo = EditorEntry.EditorInfo[OutIndex];
	// Copy the previous parameter's original info before eventually replacing it, for error reporting purposes :
	OutPreviousEditorInfo.Emplace(EditorInfo);

	if (!EditorInfo.ExpressionGuid.IsValid())
	{
		EditorInfo.ExpressionGuid = InEditorInfo.ExpressionGuid;
	}
	if (EditorInfo.Description.IsEmpty())
	{
		EditorInfo.Description = InEditorInfo.Description;
	}
	if (EditorInfo.Group.IsNone())
	{
		EditorInfo.Group = InEditorInfo.Group;
		EditorInfo.SortPriority = InEditorInfo.SortPriority;
	}

	// Still return false, to signify this parameter was already added (don't want to add it again)
	return false;
}

// Gives the function being processed, if any, a chance to override the value of the parameter named Name.
void ApplyFunctionParameterOverride(const FMaterialCachedExpressionContext& Context, FName Name, FMaterialParameterMetadata& InOutMeta)
{
	FMaterialParameterMetadata OverrideMeta;
	if (!Context.CurrentFunction || !Context.CurrentFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetParameterOverrideValue(InOutMeta.Value.Type, Name, OverrideMeta))
	{
		return;
	}
	InOutMeta.Value = OverrideMeta.Value;
	InOutMeta.ExpressionGuid = OverrideMeta.ExpressionGuid;
	InOutMeta.bUsedAsAtlasPosition = OverrideMeta.bUsedAsAtlasPosition;
	InOutMeta.ScalarAtlas = OverrideMeta.ScalarAtlas;
	InOutMeta.ScalarCurve = OverrideMeta.ScalarCurve;
}

struct FMaterialCachedExpressionDataBuilder
{
	FMaterialCachedExpressionData& Data;

	/** An expression met during the analysis, with its parameter details if it is a parameter, for the checks after the analysis. */
	struct FParsedExpressionData
	{
		UMaterialExpression* Expression = nullptr;

		// These are optional in case the expression is a Parameter
		int32 ParameterIdx = INDEX_NONE;
		FName ParameterName;

		// This could theoretically be gathered from Expression
		// but being in a Material Function can override values
		FMaterialParameterMetadata ParameterMeta;
	};
	TArray<FParsedExpressionData> ParsedExpressions;

	explicit FMaterialCachedExpressionDataBuilder(FMaterialCachedExpressionData& InData)
		: Data(InData)
	{
	}

	/** The analysis of one array of expressions, as each expression's AnalyzeCachedData sees it. */
	struct FExpressionAnalysis final : public IMaterialCachedExpressionAnalysis
	{
		FMaterialCachedExpressionDataBuilder& Builder;
		const FMaterialCachedExpressionContext& Context;
		EMaterialParameterAssociation Association;
		int32 ParameterIndex;

		FExpressionAnalysis(FMaterialCachedExpressionDataBuilder& InBuilder, const FMaterialCachedExpressionContext& InContext, EMaterialParameterAssociation InAssociation, int32 InParameterIndex)
			: Builder(InBuilder)
			, Context(InContext)
			, Association(InAssociation)
			, ParameterIndex(InParameterIndex)
		{
		}

		virtual FMaterialCachedExpressionData& GetData() override
		{
			return Builder.Data;
		}

		virtual EMaterialParameterAssociation GetAssociation() const override
		{
			return Association;
		}

		virtual int32 GetParameterIndex() const override
		{
			return ParameterIndex;
		}

		virtual void AddParameter(const FMaterialParameterInfo& ParameterInfo, const FMaterialParameterMetadata& ParameterMeta, UMaterialExpression& Source) override
		{
			// The texture such a parameter references isn't added to the referenced textures: the analysis gathers the
			// expression's textures before AnalyzeCachedData runs.
			UObject* ReferencedTexture = nullptr;
			UTextureCollection* ReferencedTextureCollection = nullptr;
			Builder.AddParameter(ParameterInfo, ParameterMeta, Source.GetAssetPathName(), ReferencedTexture, ReferencedTextureCollection, &Source);
		}

		virtual void AnalyzeFunction(UMaterialFunctionInterface* Function) override
		{
			Builder.UpdateForFunction(Context, Function, GlobalParameter, INDEX_NONE);
		}

		virtual void AnalyzeLayerFunctions(const FMaterialLayersFunctions& LayerFunctions) override
		{
			Builder.UpdateForLayerFunctions(Context, LayerFunctions);
		}

		virtual const FMaterialLayersFunctions* GetLayerOverrides() const override
		{
			return Context.LayerOverrides;
		}

		virtual bool ShouldUpdateFunctionExpressions() const override
		{
			return Context.bUpdateFunctionExpressions;
		}
	};

	FString GetParameterValueAsText(const FMaterialParameterMetadata& ParameterMeta)
	{
		switch (ParameterMeta.Value.Type)
		{
		case EMaterialParameterType::Scalar:
			return FString::Printf(TEXT("%f"), ParameterMeta.Value.AsScalar());

		case EMaterialParameterType::Vector:
			return ParameterMeta.Value.AsLinearColor().ToString();

		case EMaterialParameterType::DoubleVector:
			return ParameterMeta.Value.AsVector4d().ToString();

		case EMaterialParameterType::Texture:
			return TSoftObjectPtr<UTexture>(ParameterMeta.Value.Texture).ToString();

		case EMaterialParameterType::TextureCollection:
			return TSoftObjectPtr<UTextureCollection>(ParameterMeta.Value.TextureCollection).ToString();

		case EMaterialParameterType::ParameterCollection:
			return TSoftObjectPtr<UMaterialParameterCollection>(ParameterMeta.Value.ParameterCollection).ToString();

		case EMaterialParameterType::Font:
			return FString::Printf(TEXT("%s(%i)"), *TSoftObjectPtr<UFont>(ParameterMeta.Value.Font.Value).ToString(), ParameterMeta.Value.Font.Page);

		case EMaterialParameterType::RuntimeVirtualTexture:
			return TSoftObjectPtr<URuntimeVirtualTexture>(ParameterMeta.Value.RuntimeVirtualTexture).ToString();

		case EMaterialParameterType::SparseVolumeTexture:
			return TSoftObjectPtr<USparseVolumeTexture>(ParameterMeta.Value.SparseVolumeTexture).ToString();

		case EMaterialParameterType::ToonProfile:
			return TSoftObjectPtr<UToonProfile>(ParameterMeta.Value.ToonProfile).ToString();

		case EMaterialParameterType::MaterialCacheField:
			return TSoftObjectPtr<UMaterialCacheField>(ParameterMeta.Value.MaterialCacheField).ToString();

		case EMaterialParameterType::StaticSwitch:
			return FString::Printf(TEXT("%s%s"), ParameterMeta.Value.AsStaticSwitch() ? TEXT("true") : TEXT("false"),
				ParameterMeta.bDynamicSwitchParameter ? TEXT("(dynamic)") : TEXT(""));

		case EMaterialParameterType::StaticComponentMask:
		{
			const FStaticComponentMaskValue MaskValue = ParameterMeta.Value.AsStaticComponentMask();
			return FString::Printf(TEXT("R=%s,G=%s,B=%s,A=%s")
				, MaskValue.R ? TEXT("true") : TEXT("false")
				, MaskValue.G ? TEXT("true") : TEXT("false")
				, MaskValue.B ? TEXT("true") : TEXT("false")
				, MaskValue.A ? TEXT("true") : TEXT("false"));
		}
		default:
			return {};
		}
	}

	// Returns whether a parameter that is a duplicate has the same value as the existing one
	bool CheckDuplicateParameterValuesEqual(const int32 InExistingParamIdx, const FMaterialParameterMetadata& DuplicateParameterMeta)
	{
		switch (DuplicateParameterMeta.Value.Type)
		{
		case EMaterialParameterType::Scalar:
			return Data.ScalarValues[InExistingParamIdx] == DuplicateParameterMeta.Value.AsScalar();

		case EMaterialParameterType::Vector:
			return Data.VectorValues[InExistingParamIdx] == DuplicateParameterMeta.Value.AsLinearColor();

		case EMaterialParameterType::DoubleVector:
			return Data.DoubleVectorValues[InExistingParamIdx] == DuplicateParameterMeta.Value.AsVector4d();

		case EMaterialParameterType::Texture:
			return Data.TextureValues[InExistingParamIdx] == DuplicateParameterMeta.Value.Texture;

		case EMaterialParameterType::TextureCollection:
			return Data.TextureCollectionValues[InExistingParamIdx] == TSoftObjectPtr<UTextureCollection>(DuplicateParameterMeta.Value.TextureCollection);

		case EMaterialParameterType::ParameterCollection:
			return Data.ParameterCollectionValues[InExistingParamIdx] == TSoftObjectPtr<UMaterialParameterCollection>(DuplicateParameterMeta.Value.ParameterCollection);

		case EMaterialParameterType::Font:
			return Data.FontValues[InExistingParamIdx] == TSoftObjectPtr<UObject>(DuplicateParameterMeta.Value.Font.Value) && Data.FontPageValues[InExistingParamIdx] == DuplicateParameterMeta.Value.Font.Page;

		case EMaterialParameterType::RuntimeVirtualTexture:
			return Data.RuntimeVirtualTextureValues[InExistingParamIdx] == TSoftObjectPtr<URuntimeVirtualTexture>(DuplicateParameterMeta.Value.RuntimeVirtualTexture);

		case EMaterialParameterType::SparseVolumeTexture:
			return Data.SparseVolumeTextureValues[InExistingParamIdx] == TSoftObjectPtr<USparseVolumeTexture>(DuplicateParameterMeta.Value.SparseVolumeTexture);

		case EMaterialParameterType::ToonProfile:
			return Data.ToonProfileValues[InExistingParamIdx] == TSoftObjectPtr<UToonProfile>(DuplicateParameterMeta.Value.ToonProfile);

		case EMaterialParameterType::MaterialCacheField:
			return Data.MaterialCacheFieldValues[InExistingParamIdx] == TSoftObjectPtr<UMaterialCacheField>(DuplicateParameterMeta.Value.MaterialCacheField);

		case EMaterialParameterType::StaticSwitch:
			return (Data.StaticSwitchValues[InExistingParamIdx] == DuplicateParameterMeta.Value.AsStaticSwitch()) && (Data.DynamicSwitchValues[InExistingParamIdx] == DuplicateParameterMeta.bDynamicSwitchParameter);

		case EMaterialParameterType::StaticComponentMask:
			return Data.EditorOnlyData->StaticComponentMaskValues[InExistingParamIdx] == DuplicateParameterMeta.Value.AsStaticComponentMask();

		default:
			return true;
		}
	}

	void InsertParameterValue(const FMaterialParameterMetadata& ParameterMeta, const int32 Index, UObject*& OutReferencedTexture, UTextureCollection*& OutReferencedTextureCollection)
	{
		switch (ParameterMeta.Value.Type)
		{
		case EMaterialParameterType::Scalar:
			Data.ScalarValues.Insert(ParameterMeta.Value.AsScalar(), Index);
			Data.EditorOnlyData->ScalarMinMaxValues.Insert(FVector2D(ParameterMeta.ScalarMin, ParameterMeta.ScalarMax), Index);
			Data.EditorOnlyData->ScalarEnumerationValues.Insert(ParameterMeta.ScalarEnumeration, Index);
			Data.EditorOnlyData->ScalarEnumerationIndexValues.Insert(ParameterMeta.ScalarEnumerationIndex, Index);
			Data.ScalarPrimitiveDataIndexValues.Insert(ParameterMeta.PrimitiveDataIndex, Index);
			if (ParameterMeta.bUsedAsAtlasPosition)
			{
				Data.EditorOnlyData->ScalarCurveValues.Insert(ParameterMeta.ScalarCurve.Get(), Index);
				Data.EditorOnlyData->ScalarCurveAtlasValues.Insert(ParameterMeta.ScalarAtlas.Get(), Index);
				OutReferencedTexture = ParameterMeta.ScalarAtlas.Get();
			}
			else
			{
				Data.EditorOnlyData->ScalarCurveValues.Insert(nullptr, Index);
				Data.EditorOnlyData->ScalarCurveAtlasValues.Insert(nullptr, Index);
			}
			break;

		case EMaterialParameterType::Vector:
			Data.VectorValues.Insert(ParameterMeta.Value.AsLinearColor(), Index);
			Data.EditorOnlyData->VectorChannelNameValues.Insert(ParameterMeta.ChannelNames, Index);
			Data.EditorOnlyData->VectorUsedAsChannelMaskValues.Insert(ParameterMeta.bUsedAsChannelMask, Index);
			Data.VectorPrimitiveDataIndexValues.Insert(ParameterMeta.PrimitiveDataIndex, Index);
			break;

		case EMaterialParameterType::DoubleVector:
			Data.DoubleVectorValues.Insert(ParameterMeta.Value.AsVector4d(), Index);
			break;

		case EMaterialParameterType::Texture:
			Data.TextureValues.Insert(ParameterMeta.Value.Texture, Index);
			Data.EditorOnlyData->TextureChannelNameValues.Insert(ParameterMeta.ChannelNames, Index);
			OutReferencedTexture = ParameterMeta.Value.Texture;
			break;

		case EMaterialParameterType::TextureCollection:
			Data.TextureCollectionValues.Insert(ParameterMeta.Value.TextureCollection, Index);
			OutReferencedTextureCollection = ParameterMeta.Value.TextureCollection;
			break;

		case EMaterialParameterType::ParameterCollection:
			Data.ParameterCollectionValues.Insert(ParameterMeta.Value.ParameterCollection, Index);
			break;

		case EMaterialParameterType::Font:
			Data.FontValues.Insert(ParameterMeta.Value.Font.Value, Index);
			Data.FontPageValues.Insert(ParameterMeta.Value.Font.Page, Index);
			if (ParameterMeta.Value.Font.Value && ParameterMeta.Value.Font.Value->Textures.IsValidIndex(ParameterMeta.Value.Font.Page))
			{
				OutReferencedTexture = ParameterMeta.Value.Font.Value->Textures[ParameterMeta.Value.Font.Page];
			}
			break;

		case EMaterialParameterType::RuntimeVirtualTexture:
			Data.RuntimeVirtualTextureValues.Insert(ParameterMeta.Value.RuntimeVirtualTexture, Index);
			OutReferencedTexture = ParameterMeta.Value.RuntimeVirtualTexture;
			break;

		case EMaterialParameterType::SparseVolumeTexture:
			Data.SparseVolumeTextureValues.Insert(ParameterMeta.Value.SparseVolumeTexture, Index);
			OutReferencedTexture = ParameterMeta.Value.SparseVolumeTexture;
			break;

		case EMaterialParameterType::ToonProfile:
			Data.ToonProfileValues.Insert(ParameterMeta.Value.ToonProfile, Index);
			OutReferencedTexture = ParameterMeta.Value.ToonProfile;
			break;

		case EMaterialParameterType::MaterialCacheField:
			Data.MaterialCacheFieldValues.Insert(ParameterMeta.Value.MaterialCacheField, Index);
			break;

		case EMaterialParameterType::StaticSwitch:
			Data.StaticSwitchValues.Insert(ParameterMeta.Value.AsStaticSwitch(), Index);
			Data.DynamicSwitchValues.Insert(ParameterMeta.bDynamicSwitchParameter, Index);
			break;

		case EMaterialParameterType::StaticComponentMask:
			Data.EditorOnlyData->StaticComponentMaskValues.Insert(ParameterMeta.Value.AsStaticComponentMask(), Index);
			break;

		default:
			checkNoEntry();
			break;
		}
	}

	void AddParameter(const FMaterialParameterInfo& ParameterInfo, const FMaterialParameterMetadata& ParameterMeta, const FString& InAssetPath, UObject*& OutReferencedTexture, UTextureCollection*& OutReferencedTextureCollection, UMaterialExpression* InExpression)
	{
		check(Data.EditorOnlyData);

		if (!InAssetPath.IsEmpty())
		{
			FParameterAssetPathsEntry& Entry = Data.EditorOnlyData->AssetPathsMap.FindOrAdd(ParameterInfo.Name);
			TMap<FString, int32>& AssetPaths = Entry.AssetPaths;

			int32& PathsCounter = AssetPaths.FindOrAdd(InAssetPath);
			++PathsCounter;
		}

		const FMaterialCachedParameterEditorInfo EditorInfo(ParameterMeta.ExpressionGuid, ParameterMeta.Description, ParameterMeta.Group, ParameterMeta.SortPriority);
		int32 Index = INDEX_NONE;
		TOptional<FMaterialCachedParameterEditorInfo> PreviousEditorInfo;

		const bool bNonDuplicate = TryAddParameter(Data, ParameterMeta.Value.Type, ParameterInfo, EditorInfo, Index, PreviousEditorInfo);
		if (bNonDuplicate)
		{
			InsertParameterValue(ParameterMeta, Index, OutReferencedTexture, OutReferencedTextureCollection);
		}

		FParsedExpressionData ExpressionData;
		ExpressionData.ParameterIdx = Index;
		ExpressionData.ParameterMeta = ParameterMeta;
		ExpressionData.Expression = InExpression;
		ExpressionData.ParameterName = ParameterInfo.Name;

		ParsedExpressions.Add(ExpressionData);
	}

	void UpdateForFunction(const FMaterialCachedExpressionContext& Context, UMaterialFunctionInterface* Function, EMaterialParameterAssociation Association, int32 ParameterIndex)
	{
		if (!Function)
		{
			return;
		}

		// Update expressions for all dependent functions first, before processing the remaining expressions in this function
		// This is important so we add parameters in the proper order (parameter values are latched the first time a given parameter name is encountered)
		FMaterialCachedExpressionContext LocalContext(Context);
		LocalContext.CurrentFunction = Function;
		LocalContext.bUpdateFunctionExpressions = false; // we update functions explicitly

		auto ProcessFunction = [this, &LocalContext, Association, ParameterIndex](UMaterialFunctionInterface* InFunction) -> bool
		{
			UpdateForExpressions(LocalContext, InFunction->GetExpressions(), Association, ParameterIndex);

			FMaterialFunctionInfo NewFunctionInfo;
			NewFunctionInfo.Function = InFunction;
			NewFunctionInfo.StateId = InFunction->StateId;
			Data.FunctionInfos.Add(NewFunctionInfo);
			Data.FunctionInfosStateCRC = FCrc::TypeCrc32(InFunction->StateId, Data.FunctionInfosStateCRC);

			return true;
		};
		Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(ProcessFunction);

		ProcessFunction(Function);
	}

	void UpdateForLayerFunctions(const FMaterialCachedExpressionContext& Context, const FMaterialLayersFunctions& LayerFunctions)
	{
		for (int32 LayerIndex = 0; LayerIndex < LayerFunctions.Layers.Num(); ++LayerIndex)
		{
			UpdateForFunction(Context, LayerFunctions.Layers[LayerIndex], LayerParameter, LayerIndex);
		}

		for (int32 BlendIndex = 0; BlendIndex < LayerFunctions.Blends.Num(); ++BlendIndex)
		{
			UpdateForFunction(Context, LayerFunctions.Blends[BlendIndex], BlendParameter, BlendIndex);
		}
	}

	void UpdateForExpressions(const FMaterialCachedExpressionContext& Context, TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions, EMaterialParameterAssociation Association, int32 ParameterIndex)
	{
		check(Data.EditorOnlyData);

		// Enabled specific quality levels based on material quality level closure count difference as compared to ignoring per material quality level constraints.
		// See r.Substrate.MaterialQualityLevelsClosuresPerPixel.
		if (Substrate::IsSubstrateEnabled() && !Substrate::IsSubstrateBlendableGBufferEnabled(GMaxRHIShaderPlatform))
		{
			uint32 ReferenceClosurePerPixelCount = Substrate::GetClosurePerPixel(GMaxRHIShaderPlatform, Substrate::IgnoreMaterialQualityLevelsForClosurePerPixel);
			for (int32 MaterialQualityLevel = 0; MaterialQualityLevel < EMaterialQualityLevel::Num; MaterialQualityLevel++)
			{
				if (ReferenceClosurePerPixelCount != Substrate::GetClosurePerPixel(GMaxRHIShaderPlatform, MaterialQualityLevel))
				{
					Data.QualityLevelsUsed[MaterialQualityLevel] = true;
				}
			}
		}

		// Landscape grass-output expressions are harvested through this provider so the analysis does not
		// reference Landscape's expression and grass-type classes. Null when Landscape is not loaded.
		IMaterialGrassDataProvider* GrassProvider = GetMaterialGrassDataProvider();

		FExpressionAnalysis Analysis(*this, Context, Association, ParameterIndex);

		for (UMaterialExpression* Expression : Expressions)
		{
			if (!Expression)
			{
				continue;
			}

			UObject* ReferencedTexture = nullptr;
			UTextureCollection* ReferencedTextureCollection = nullptr;

			// Add any expression specific custom shader tags
			TArray<FName> ShaderTags;
			Expression->GetShaderTags(ShaderTags);
			Data.EditorOnlyData->ShaderTags.Append(ShaderTags);

			// What the expression uses besides what its class and its inputs tell, e.g. what the code it holds reads and sets.
			UpdateForExpressions(Context, Expression->GetEquivalentExpressions(), Association, ParameterIndex);

			FMaterialParameterMetadata ParameterMeta;
			if (Expression->GetParameterValue(ParameterMeta))
			{
				const FName ParameterName = Expression->GetParameterName();

				ApplyFunctionParameterOverride(Context, ParameterName, ParameterMeta);

				const FMaterialParameterInfo ParameterInfo(ParameterName, Association, ParameterIndex);

				const FString AssetPath = Expression->GetAssetPathName();

				// Try add the parameter. If this fails, the parameter is being added twice with different values. Report it as error.
				AddParameter(ParameterInfo, ParameterMeta, AssetPath, ReferencedTexture, ReferencedTextureCollection, Expression);
			}
			else
			{
				FParsedExpressionData ExpressionData;
				ExpressionData.Expression = Expression;
				ParsedExpressions.Add(ExpressionData);
			}

			TArray<TPair<FName, FMaterialParameterMetadata>> InnerParameters;
			Expression->GetInnerParameters(InnerParameters);
			for (TPair<FName, FMaterialParameterMetadata>& InnerParameter : InnerParameters)
			{
				FMaterialParameterMetadata& InnerMeta = InnerParameter.Value;
				ApplyFunctionParameterOverride(Context, InnerParameter.Key, InnerMeta);

				UObject* DeclaredReferencedTexture = nullptr;
				UTextureCollection* DeclaredReferencedTextureCollection = nullptr;
				AddParameter(FMaterialParameterInfo(InnerParameter.Key, Association, ParameterIndex), InnerMeta, Expression->GetAssetPathName(), DeclaredReferencedTexture, DeclaredReferencedTextureCollection, Expression);

				// The texture the expression reads, also when a parameter of the same name was added first, e.g. with another
				// override: the translation resolves it among the referenced textures.
				if (UObject* InnerTexture = DeclaredReferencedTexture ? DeclaredReferencedTexture : InnerMeta.Value.AsTextureObject())
				{
					Data.EditorOnlyData->EditorReferencedDefaultTextures.AddUnique(InnerTexture);
				}

				// The material reads the texture collection, also when a parameter of the same name was added first, like the
				// one of a Texture Collection Parameter expression.
				if (InnerMeta.Value.Type == EMaterialParameterType::TextureCollection && InnerMeta.Value.TextureCollection)
				{
					Data.ReferencedTextureCollections.AddUnique(InnerMeta.Value.TextureCollection);
				}

				// The material reads the parameter collection, like the one of a Collection Parameter expression.
				if (InnerMeta.Value.Type == EMaterialParameterType::ParameterCollection && InnerMeta.Value.ParameterCollection)
				{
					FMaterialParameterCollectionInfo NewInfo;
					NewInfo.ParameterCollection = InnerMeta.Value.ParameterCollection;
					NewInfo.StateId = InnerMeta.Value.ParameterCollection->StateId;
					Data.ParameterCollectionInfos.AddUnique(NewInfo);
				}
			}

			if (ReferencedTexture)
			{
				Data.EditorOnlyData->EditorReferencedDefaultTextures.AddUnique(ReferencedTexture);
			}
			else if (ReferencedTextureCollection)
			{
				Data.ReferencedTextureCollections.AddUnique(ReferencedTextureCollection);
			}
			else if (UTextureCollection* TextureCollection = Expression->GetReferencedTextureCollection())
			{
				Data.ReferencedTextureCollections.AddUnique(TextureCollection);
			}
			else if (Expression->CanReferenceTexture())
			{
				// We first try to extract the referenced texture from the parameter value, that way we'll also get the proper texture in case value is overriden by a function instance
				const UMaterialExpression::ReferencedTextureArray ExpressionReferencedTextures = Expression->GetReferencedTextures();
				for (UObject* ExpressionReferencedTexture : ExpressionReferencedTextures)
				{
					Data.EditorOnlyData->EditorReferencedDefaultTextures.AddUnique(ExpressionReferencedTexture);
				}
			}

			Expression->GetLandscapeLayerNames(Data.EditorOnlyData->LandscapeLayerNames);

			Expression->GetIncludeFilePaths(Data.EditorOnlyData->ExpressionIncludeFilePaths);

			if (GrassProvider)
			{
				GrassProvider->GatherGrassTypes(Expression, Data);
			}

			// What the expression's class tells about the material, e.g. that it has a given output.
			Expression->AnalyzeCachedData(Analysis);
		}

		if (Data.bHasMaterialCacheOutput)
		{
			// With the equivalent expressions, which were analyzed before the cache output may have been found.
			IMaterialBuildEngineHost& EngineHost = GetEngineHost();
			auto IsNonUVDerived = [this, &EngineHost](const UMaterialExpression* MaterialExpression)
			{
				return MaterialExpression && EngineHost.IsMaterialCacheExpressionNonUVDerived(*MaterialExpression, Data.MaterialCacheUVCoordinatesUsedMask);
			};
			for (UMaterialExpression* MaterialExpression : Expressions)
			{
				if (IsNonUVDerived(MaterialExpression) || (MaterialExpression && MaterialExpression->GetEquivalentExpressions().ContainsByPredicate(IsNonUVDerived)))
				{
					Data.bMaterialCacheHasNonUVDerivedExpression = true;
					break;
				}
			}
		}
	}

	void DoPostAnalyzeChecks()
	{
		// This should be extended if more Post Analyze checks get added
		if (!GPedanticErrorChecksEnabled)
		{
			return;
		}

		for (const FParsedExpressionData& ParameterData : ParsedExpressions)
		{
			if (ParameterData.ParameterIdx == INDEX_NONE)
			{
				continue;
			}

			const bool bEqualValues = CheckDuplicateParameterValuesEqual(ParameterData.ParameterIdx, ParameterData.ParameterMeta);
			const FString CurrentParamValueText = GetParameterValueAsText(ParameterData.ParameterMeta);

			FMaterialCachedExpressionData::FParamExpressionsValues& ParamExpressionsValues = Data.ParameterExpressionsAndValues.FindOrAdd(ParameterData.ParameterName);
			ParamExpressionsValues.ExpressionsValues.AddUnique({ ParameterData.Expression, CurrentParamValueText });
			ParamExpressionsValues.bHasDuplicatesWithDifferentValues |= !bEqualValues;
		}
	}
};

} // anonymous namespace

void AnalyzeMaterialCachedExpressionData(FMaterialCachedExpressionData& CachedData, TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions, const FMaterialLayersFunctions* LayersOverrides)
{
	FMaterialCachedExpressionDataBuilder Builder(CachedData);

	FMaterialCachedExpressionContext Context;
	Context.LayerOverrides = LayersOverrides;

	Builder.UpdateForExpressions(Context, Expressions, EMaterialParameterAssociation::GlobalParameter, INDEX_NONE);

	Builder.DoPostAnalyzeChecks();
}

void AnalyzeMaterialGraphCachedExpressionData(FMaterialCachedExpressionData& CachedData, UMaterial& Material, const FMaterialLayersFunctions* LayersOverrides)
{
	FMaterialBuildData& BuildData = Material.GetPartial<FMaterialBuildData>();
	if (!Material.bUseMaterialAttributes)
	{
		for (int32 PropertyIndex = 0; PropertyIndex < MP_MAX; ++PropertyIndex)
		{
			const EMaterialProperty Property = (EMaterialProperty)PropertyIndex;
			const FExpressionInput* Input = BuildData.GetExpressionInputForProperty(Property);
			if (Input && Input->IsConnected())
			{
				CachedData.SetPropertyConnected(Property);
			}
		}
	}

	AnalyzeMaterialCachedExpressionData(CachedData, BuildData.GetExpressions(), LayersOverrides);
}

void AnalyzeFunctionReferences(FMaterialCachedExpressionData& CachedData, TConstArrayView<TObjectPtr<UMaterialFunctionInterface>> Functions)
{
	FMaterialCachedExpressionDataBuilder Builder(CachedData);
	const FMaterialCachedExpressionContext Context;
	for (TObjectPtr<UMaterialFunctionInterface> const& Function : Functions)
	{
		Builder.UpdateForFunction(Context, Function.Get(), EMaterialParameterAssociation::GlobalParameter, INDEX_NONE);
	}
}

void ValidateMaterialCachedExpressionData(FMaterialCachedExpressionData& CachedData, const UMaterialInterface& Material)
{
	if (CachedData.EditorOnlyData)
	{
		for (int32 TypeIndex = 0; TypeIndex < NumMaterialParameterTypes; ++TypeIndex)
		{
			const FMaterialCachedParameterEditorEntry& EditorEntry = CachedData.EditorOnlyData->EditorEntries[TypeIndex];
			const FMaterialCachedParameterEntry& Entry = CachedData.GetParameterTypeEntry((EMaterialParameterType)TypeIndex);
			check(EditorEntry.EditorInfo.Num() == Entry.ParameterInfoSet.Num());
		}
		FMaterialLayersFunctions::Validate(CachedData.MaterialLayers, CachedData.EditorOnlyData->MaterialLayers);

		TArray<FShaderCompilerError> Errors;
		if (!FPlatformProperties::RequiresCookedData() && AllowShaderCompiling())
		{
			for (auto PathIt = CachedData.EditorOnlyData->ExpressionIncludeFilePaths.CreateIterator(); PathIt; ++PathIt)
			{
				const FString& IncludeFilePath = *PathIt;
				bool bValidExpressionIncludePath = false;

				if (!IncludeFilePath.IsEmpty())
				{
					// Mute log errors by using the variant that gives use the errors instead of logging them.
					FString ValidatedPath = GetShaderSourceFilePath(IncludeFilePath, &Errors);

					// Keep the array small during the loop since we don't care about errors.
					Errors.Reset();

					bValidExpressionIncludePath = !ValidatedPath.IsEmpty() && FPaths::FileExists(ValidatedPath);
				}

				if (!bValidExpressionIncludePath)
				{
					UE_LOGF(LogMaterial, Warning, "Expression include file path '%ls' is invalid, removing from cached data for material '%ls'.", *IncludeFilePath, *Material.GetPathName());
					PathIt.RemoveCurrent();
				}
			}
		}

		// Sort to make hashing less dependent on the order of expression visiting
		CachedData.EditorOnlyData->ExpressionIncludeFilePaths.Sort(TLess<>());
	}
}

bool IsPedanticErrorChecksEnabled()
{
	return GPedanticErrorChecksEnabled;
}

} // namespace UE::MaterialBuild

#endif // WITH_EDITOR
