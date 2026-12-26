// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Editor/IEditorEngineProvider.h"
#include "Editor/IEditorMaterialGraphProvider.h"
#include "EditorSupportDelegates.h"
#include "Engine/Engine.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCube.h"
#include "Engine/VolumeTexture.h"
#include "EngineModule.h"
#include "Framework/Notifications/NotificationManager.h"
#include "MaterialCache/MaterialCacheMaterial.h"
#include "MaterialShaderType.h"
#include "MaterialShared.h"
#include "Materials/HLSLMaterialTranslator.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialBuildEngineFixups.h"
#include "Materials/MaterialBuildLoadFixups.h"
#include "Materials/MaterialEditorBridge.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionAbsorptionMediumMaterialOutput.h"
#include "Materials/MaterialExpressionEditorFunctions.h"
#include "Materials/MaterialExpressionGraphData.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionSingleLayerWaterMaterialOutput.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialExpressionThinTranslucentMaterialOutput.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialRenderProxy.h"
#include "Materials/MaterialShaderMapKey.h"
#include "Materials/MaterialSharedBuild.h"
#include "Materials/MaterialUpdateContext.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "ObjectCacheContext.h"
#include "RendererInterface.h"
#include "ShaderCompiler.h"
#include "Styling/CoreStyle.h"
#include "UObject/ConstructorHelpers.h"
#include "Widgets/Notifications/SNotificationList.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

namespace UE::Materials::Private
{

/** Removes the graph pins of removed attributes and points the others at their new position, so that ReconstructNode carries their links over. */
static void RemapGraphPins(UEdGraphNode* GraphNode, TConstArrayView<int32> OldToNewPin, EEdGraphPinDirection PinDirection)
{
	// Pins are looked up by position, so collect them all before removing any
	TArray<UEdGraphPin*> OldGraphPins;
	for (int32 OldPinIndex = 0; OldPinIndex < OldToNewPin.Num(); ++OldPinIndex)
	{
		OldGraphPins.Add(GraphNode->GetPinWithDirectionAt(OldPinIndex, PinDirection));
	}

	for (int32 OldPinIndex = 0; OldPinIndex < OldGraphPins.Num(); ++OldPinIndex)
	{
		if (UEdGraphPin* GraphPin = OldGraphPins[OldPinIndex])
		{
			if (OldToNewPin[OldPinIndex] == INDEX_NONE)
			{
				GraphPin->BreakAllPinLinks();
				GraphNode->RemovePin(GraphPin);
			}
			else
			{
				GraphPin->SourceIndex = OldToNewPin[OldPinIndex];
			}
		}
	}
}

/** Gives the material build the worlds, the material editors and the renderer. Installed at static initialization, so it is in place before any material loads. */
class FEngineMaterialBuildEngineHost final : public IMaterialBuildEngineHost
{
public:
	FEngineMaterialBuildEngineHost()
	{
		UE::MaterialBuild::SetEngineHost(this);
	}

	virtual FMaterialUpdateContext* BeginMaterialUpdate(uint32 Options, EShaderPlatform ShaderPlatform) override
	{
		return new FMaterialUpdateContext(Options, ShaderPlatform);
	}

	virtual void EndMaterialUpdate(FMaterialUpdateContext& Context) override
	{
		delete &Context;
	}

	virtual void AddMaterialToUpdate(FMaterialUpdateContext& Context, UMaterial& Material) override
	{
		Context.AddMaterial(&Material);
	}

	virtual void AddMaterialInstanceToUpdate(FMaterialUpdateContext& Context, UMaterialInstance& Instance) override
	{
		Context.AddMaterialInstance(&Instance);
	}

	virtual bool IsPlayingSessionInEditor() const override
	{
		const IEditorEngineProvider* EditorEngine = GetEditorEngineProvider();
		return EditorEngine && EditorEngine->IsPlayingSessionInEditor();
	}

	virtual void ModifyMaterialGraph(UMaterial& Material) override
	{
		GEditorMaterialGraphProvider->ModifyMaterialGraph(&Material);
	}

	virtual void RebuildMaterialGraph(UMaterial& Material) override
	{
		GEditorMaterialGraphProvider->RebuildMaterialGraph(&Material);
	}

	virtual void MarkMaterialGraphPackageDirty(UMaterial& Material) override
	{
		GEditorMaterialGraphProvider->MarkMaterialGraphPackageDirty(&Material);
	}

	virtual void InitExpressions(UMaterial& Material) override
	{
		if (FMaterialEditorBridge::InitExpressions)
		{
			FMaterialEditorBridge::InitExpressions(&Material);
		}
	}

	virtual void RebuildMaterialInstanceEditors(UMaterial* BaseMaterial) override
	{
		if (FMaterialEditorBridge::RebuildMaterialInstanceEditors)
		{
			FMaterialEditorBridge::RebuildMaterialInstanceEditors(BaseMaterial);
		}
	}

	virtual bool CanGetReachableMaterialParameters() const override
	{
		return !!FMaterialEditorBridge::GetReachableMaterialParameters;
	}

	virtual void GetReachableMaterialParameters(const UMaterial* BaseMaterial, UMaterialInstance& Instance, TArray<FMaterialParameterInfo>& OutParameters) override
	{
		FMaterialEditorBridge::GetReachableMaterialParameters(BaseMaterial, &Instance, OutParameters);
	}

	virtual void OnMaterialUsageFlagsChanged(UMaterial& Material, int32 Usage) override
	{
		FEditorSupportDelegates::MaterialUsageFlagsChanged.Broadcast(&Material, Usage);
	}

	virtual TOptional<bool> IsUserModulePackage(const UPackage* Package) const override
	{
		if (FEditorSupportDelegates::IsUserModulePackage.IsBound())
		{
			return FEditorSupportDelegates::IsUserModulePackage.Execute(Package);
		}
		return {};
	}

	virtual void FlushVirtualTextureCache() override
	{
		GetRendererModule().FlushVirtualTextureCache();
	}

	virtual bool HasMaterialOutputExpression(const UMaterial& Material, EMaterialOutputExpression Output) const override
	{
		const FMaterialBuildEngineData& BuildData = Material.GetPartial<FMaterialBuildEngineData>();
		switch (Output)
		{
		case EMaterialOutputExpression::SingleLayerWater:
			return BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSingleLayerWaterMaterialOutput>();
		case EMaterialOutputExpression::ThinTranslucent:
			return BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionThinTranslucentMaterialOutput>();
		case EMaterialOutputExpression::AbsorptionMedium:
			return BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionAbsorptionMediumMaterialOutput>();
		}
		checkNoEntry();
		return false;
	}

	virtual void PublishToRenderState(TArrayView<UMaterialInterface*> Owners) override
	{
		FObjectCacheContextScope ObjectCacheScope;

		// The uniform expressions of the owners and of every instance rendering with their resources were cached while the
		// resources had no shader map. Recache each one directly: UMaterial::RecacheUniformExpressions walks all instances.
		for (UMaterialInterface* Affected : ObjectCacheScope.GetContext().GetMaterialsAffectedByMaterials(Owners))
		{
			if (const UMaterialInstance* Instance = Cast<UMaterialInstance>(Affected))
			{
				Instance->RecacheUniformExpressions(true);
			}
			else if (FMaterialRenderProxy* RenderProxy = Affected->GetRenderProxy())
			{
				RenderProxy->CacheUniformExpressions_GameThread(true);
			}
		}

		// Primitives created while the resources were pending captured state without their shader maps.
		GShaderCompilingManager->PropagateMaterialInterfaceChangesToPrimitives(Owners, 0);
	}

	virtual void RedrawViewports() override
	{
		FEditorSupportDelegates::RedrawAllViewports.Broadcast();
	}

	virtual void OnMaterialAggregateCycleCleared(const UMaterialAggregate& Aggregate, FName AttributeName) override
	{
		const FString Message = FString::Printf(TEXT("Setting '%s' to reference material aggregate '%s' would introduce a cyclic dependency."), *AttributeName.ToString(), *Aggregate.GetName());

		FNotificationInfo Info(FText::FromString(Message));
		Info.ExpireDuration = 2.5f;
		Info.bFireAndForget = true;
		// Null without a Slate application, as in commandlets.
		if (const TSharedPtr<SNotificationItem> Notification = FSlateNotificationManager::Get().AddNotification(Info))
		{
			Notification->SetCompletionState(SNotificationItem::CS_Fail);
		}
	}

	virtual void OnMeshPaintDefaultTextureCleared(const UMaterialExpressionTextureBase& Expression) override
	{
		FText ErrorMessage = LOCTEXT("MeshPaintDefaultTextureErrorDefault","Only one texture can be set as the Mesh Paint Default Texture, disabling previous default");
		if (Expression.Texture != nullptr)
		{
			FFormatNamedArguments Args;
			Args.Add( TEXT("TextureName"), FText::FromString( Expression.Texture->GetName() ) );
			ErrorMessage = FText::Format(LOCTEXT("MeshPaintDefaultTextureErrorTextureKnown","Only one texture can be set as the Mesh Paint Default Texture, disabling {TextureName}"), Args );
		}

		FNotificationInfo Info( ErrorMessage );
		Info.ExpireDuration = 5.0f;
		Info.Image = FCoreStyle::Get().GetBrush(TEXT("MessageLog.Error"));

		FSlateNotificationManager::Get().AddNotification(Info);
	}

	virtual void OnNumericParameterDefaultChanged(UMaterialExpression& Expression, EMaterialParameterType Type, FName ParameterName, const UE::Shader::FValue& Value) override
	{
		FEditorSupportDelegates::NumericParameterDefaultChanged.Broadcast(&Expression, Type, ParameterName, Value);
	}

	virtual void ReconstructExpressionGraphNode(UMaterialExpression& Expression) override
	{
		if (UEdGraphNode* GraphNode = Expression.GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	virtual void RecreateExpressionGraphNode(UMaterialExpression& Expression) override
	{
		if (UEdGraphNode* GraphNode = Expression.GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GEditorMaterialGraphProvider->RecreateAndLinkMaterialGraphNode(GraphNode);
		}
	}

	virtual void RemapExpressionGraphPins(UMaterialExpression& Expression, TConstArrayView<int32> OldToNewPin, bool bInputPins, bool bOutputPins) override
	{
		UEdGraphNode* GraphNode = Expression.GetPartial<FMaterialExpressionGraphData>().GraphNode;
		if (!GraphNode)
		{
			return;
		}

		GraphNode->Modify();
		if (bInputPins)
		{
			RemapGraphPins(GraphNode, OldToNewPin, EGPD_Input);
		}
		if (bOutputPins)
		{
			RemapGraphPins(GraphNode, OldToNewPin, EGPD_Output);
		}
		GraphNode->ReconstructNode();
	}

	virtual void RefreshExpressionPropertyPin(UMaterialExpression& Expression, FName PropertyName) override
	{
		UEdGraphNode* GraphNode = Expression.GetPartial<FMaterialExpressionGraphData>().GraphNode;
		if (!GraphNode)
		{
			return;
		}

		FMaterialExpressionEditorFunctions& EditorFunctions = Expression.GetPartial<FMaterialExpressionEditorFunctions>();
		const TArray<FProperty*> PropertyInputs = EditorFunctions.GetPropertyInputs();
		const int32 PropertyIndex = PropertyInputs.IndexOfByPredicate([PropertyName](const FProperty* Property) { return Property && Property->GetFName() == PropertyName; });
		if (PropertyIndex == INDEX_NONE)
		{
			return;
		}

		// The property pins come after the pins of the expression's inputs
		const int32 PinIndex = Expression.CountInputs() + PropertyIndex;
		if (UEdGraphPin* Pin = GraphNode->GetPinAt(PinIndex))
		{
			Pin->Modify();
			Pin->DefaultValue = EditorFunctions.GetInputPinDefaultValue(PinIndex);
		}
	}

	virtual void RefreshExpressionGraphNode(UMaterialExpression& Expression) override
	{
		Expression.GetPartial<FMaterialExpressionEditorFunctions>().RefreshNode(/*bUpdatePreview*/ true);
	}

	virtual void ForcePropertyWindowRebuild(UObject& Object) override
	{
		FEditorSupportDelegates::ForcePropertyWindowRebuild.Broadcast(&Object);
	}

	virtual bool IsMaterialCacheExpressionNonUVDerived(const UMaterialExpression& Expression, uint64& UVChannelsUsedMask) const override
	{
		return MaterialCacheIsExpressionNonUVDerived(&Expression, UVChannelsUsedMask);
	}

	virtual bool IsMaterialFunctionBoundary(const UMaterialExpression& Expression) const override
	{
		return Expression.IsA<UMaterialExpressionMaterialFunctionCall>() || Expression.IsA<UMaterialExpressionMaterialAttributeLayers>();
	}

	virtual UTexture* GetDefaultTexture() const override
	{
		return GEngine ? GEngine->DefaultTexture.Get() : nullptr;
	}

	virtual UTexture* GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture Kind) override
	{
		// FObjectFinder may only run while an object is being constructed, so call this only from constructors. Each static
		// loads its texture once, on the first call.
		if (Kind == EMaterialExpressionDefaultTexture::VolumeTexture)
		{
			static ConstructorHelpers::FObjectFinder<UVolumeTexture> DefaultVolumeTexture(TEXT("/Engine/EngineResources/DefaultVolumeTexture"));
			return DefaultVolumeTexture.Object;
		}
		if (Kind == EMaterialExpressionDefaultTexture::TextureCube)
		{
			static ConstructorHelpers::FObjectFinder<UTextureCube> DefaultTextureCube(TEXT("/Engine/EngineResources/DefaultTextureCube"));
			return DefaultTextureCube.Object;
		}
		static ConstructorHelpers::FObjectFinder<UTexture2D> DefaultTexture2D(TEXT("/Engine/EngineResources/DefaultTexture"));
		return DefaultTexture2D.Object;
	}

	// The class default objects got the textures when they were built.
	virtual void LoadMaterialExpressionDefaultTextures() override {}

	// FHLSLMaterialTranslator is single-use: after Translate() returns RetryWithoutDDC, a fresh instance is placement-newed
	// on the same storage to avoid a heap allocation.
	virtual bool TranslateMaterialToHLSLLegacy(const FTranslateMaterialParams& Params, FMaterialCompilationOutput& OutCompilationOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>& OutMaterialEnvironment, bool& bOutWasCacheHit) override
	{
		const FMaterialShaderMapId& ShaderMapId = *Params.ShaderMapId;
		FUtf8String DDCKeyString = GetMaterialShaderMapKeyString(ShaderMapId, FConservativeShaderParameters(Params.Material), Params.Material->GetShaderPlatform(), false);
		// The DDC key does not encode validation mode and validation mode translation forces DDC off.
		const bool bDisableDDC = Params.bForceDisableTranslationDDC || Params.bValidationMode;

		FHLSLMaterialTranslator Translator(Params.Material, OutCompilationOutput, *Params.StaticParameters, Params.Material->GetShaderPlatform(), Params.Material->GetQualityLevel(), ShaderMapId.FeatureLevel, Params.TargetPlatform, &ShaderMapId.SubstrateCompilationConfig, DDCKeyString);
		Translator.EnableValidationMode(Params.bValidationMode);
		EHLSLMaterialTranslatorResult Result = Translator.Translate(bDisableDDC);

		if (Result == EHLSLMaterialTranslatorResult::RetryWithoutDDC)
		{
			OutCompilationOutput = {};
			Translator.~FHLSLMaterialTranslator();
			new (&Translator) FHLSLMaterialTranslator(Params.Material, OutCompilationOutput, *Params.StaticParameters, Params.Material->GetShaderPlatform(), Params.Material->GetQualityLevel(), ShaderMapId.FeatureLevel, Params.TargetPlatform, &ShaderMapId.SubstrateCompilationConfig, DDCKeyString);
			Translator.EnableValidationMode(Params.bValidationMode);
			Result = Translator.Translate(true);
		}

		// Reflects the attempt that produced the results: a RetryWithoutDDC re-run forces DDC off, so this is false whenever
		// the material was translated.
		bOutWasCacheHit = Translator.WasResultRetrievedFromDDC();

		if (Result != EHLSLMaterialTranslatorResult::Success)
		{
			return false;
		}

		OutMaterialEnvironment = new FSharedShaderCompilerEnvironment(Params.Material->GetDebugGroupName());
		OutMaterialEnvironment->TargetPlatform = Params.TargetPlatform;
		Translator.GetMaterialEnvironment(Params.Material->GetShaderPlatform(), *OutMaterialEnvironment);

		// Register under the virtual path that .usf shaders #include; the exact path is hardcoded in the base shader files.
		FString MaterialShaderCode = Translator.GetMaterialShaderCode();
		OutMaterialEnvironment->IncludeVirtualPathToContentsMap.Add(TEXT("/Engine/Generated/Material.ush"), MoveTemp(MaterialShaderCode));

		return true;
	}

	virtual void ReorderMaterialAttributeInputs(UMaterial& Material) override
	{
		UE::MaterialBuild::ReorderMaterialAttributeInputs(Material);
	}

	virtual void ApplyPostPropagateFixups(UMaterial& Material) override
	{
		FMaterialBuildEngineFixups::ApplyPostPropagateFixups(Material);
	}

	virtual bool FixFeatureLevelNodesForSM6(TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions) override
	{
		return UE::MaterialBuild::FixFeatureLevelNodesForSM6(Expressions);
	}

	virtual bool IsRefractionPinPluggedIn(UMaterial& Material) override
	{
		return FMaterialBuildEngineFixups::IsRefractionPinPluggedIn(Material, Material.GetEditorOnlyData());
	}

	virtual void UpdateSubstratePropertyConnectedMask(UMaterialEditorOnlyData& EditorOnly, FMaterialCachedExpressionData& CachedExpressionData) override
	{
		FMaterialBuildEngineFixups::UpdateSubstratePropertyConnectedMask(&EditorOnly, &CachedExpressionData);
	}
};

static FEngineMaterialBuildEngineHost GEngineMaterialBuildEngineHost;

} // namespace UE::Materials::Private

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
