// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/MaterialUpdateScope.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "TestHarness.h"

namespace UE::MaterialBuild::Tests
{

// An engine host for the MaterialBuild tests that records the calls. A material update context is opaque to the build, so
// any address stands for one.
class FRecordingHost final : public IMaterialBuildEngineHost
{
public:
	int32 NumBegun = 0;
	int32 NumEnded = 0;
	uint32 LastOptions = EMaterialUpdateOptions::Default;
	EShaderPlatform LastPlatform = SP_NumPlatforms;
	TArray<UMaterial*> AddedMaterials;
	TArray<UMaterialInstance*> AddedInstances;
	TArray<FMaterialUpdateContext*> AddedTo;
	int32 NumUsageChanges = 0;
	TArray<UMaterialInterface*> Published;
	int32 NumRedraws = 0;
	TArray<FName> ClearedAggregateAttributes;
	TArray<const UMaterialExpressionTextureBase*> ClearedMeshPaintDefaults;
	int32 NumReconstructedNodes = 0;
	int32 NumRecreatedNodes = 0;
	int32 NumRefreshedNodes = 0;
	struct FPinRemap
	{
		TArray<int32> OldToNewPin;
		bool bInputPins;
		bool bOutputPins;
	};
	TArray<FPinRemap> PinRemaps;
	TArray<FString> CompositeGraphNames;
	TArray<UMaterialExpression*> RebuiltNodes;
	TArray<FName> RefreshedPropertyPins;
	int32 NumPropertyWindowRebuilds = 0;
	UTexture* DefaultTexture = nullptr;
	// What GetMaterialExpressionDefaultTexture returns for each kind, and the kinds it was asked for.
	UTexture* ExpressionDefaultTexture2D = nullptr;
	UTexture* ExpressionDefaultTextureCube = nullptr;
	UTexture* ExpressionDefaultVolumeTexture = nullptr;
	TArray<EMaterialExpressionDefaultTexture> ExpressionDefaultTextureKinds;

	// What the legacy translations return, how many ran, and whether the last one was asked for the new HLSL generator.
	bool bLegacyTranslationSucceeds = true;
	int32 NumLegacyTranslations = 0;
	bool bLastLegacyUsedNewHLSLGenerator = false;

	TArray<FString> LoadSteps;

	FMaterialUpdateContext* GetFakeContext()
	{
		return reinterpret_cast<FMaterialUpdateContext*>(&FakeContextStorage);
	}

	virtual FMaterialUpdateContext* BeginMaterialUpdate(uint32 Options, EShaderPlatform ShaderPlatform) override
	{
		++NumBegun;
		LastOptions = Options;
		LastPlatform = ShaderPlatform;
		return GetFakeContext();
	}
	virtual void EndMaterialUpdate(FMaterialUpdateContext& Context) override
	{
		CHECK(&Context == GetFakeContext());
		++NumEnded;
	}
	virtual void AddMaterialToUpdate(FMaterialUpdateContext& Context, UMaterial& Material) override
	{
		AddedTo.Add(&Context);
		AddedMaterials.Add(&Material);
	}
	virtual void AddMaterialInstanceToUpdate(FMaterialUpdateContext& Context, UMaterialInstance& Instance) override
	{
		AddedTo.Add(&Context);
		AddedInstances.Add(&Instance);
	}
	virtual bool IsPlayingSessionInEditor() const override { return true; }
	virtual void ModifyMaterialGraph(UMaterial&) override {}
	virtual void RebuildMaterialGraph(UMaterial&) override {}
	virtual void MarkMaterialGraphPackageDirty(UMaterial&) override {}
	virtual void InitExpressions(UMaterial&) override {}
	virtual void RebuildMaterialInstanceEditors(UMaterial*) override {}
	virtual bool CanGetReachableMaterialParameters() const override { return true; }
	virtual void GetReachableMaterialParameters(const UMaterial*, UMaterialInstance&, TArray<FMaterialParameterInfo>&) override {}
	virtual void OnMaterialUsageFlagsChanged(UMaterial&, int32) override { ++NumUsageChanges; }
	virtual TOptional<bool> IsUserModulePackage(const UPackage*) const override { return false; }
	virtual void FlushVirtualTextureCache() override {}
	virtual void PublishToRenderState(TArrayView<UMaterialInterface*> Owners) override { Published.Append(Owners); }
	virtual void RedrawViewports() override { ++NumRedraws; }
	virtual void OnMaterialAggregateCycleCleared(const UMaterialAggregate&, FName AttributeName) override
	{
		ClearedAggregateAttributes.Add(AttributeName);
	}
	virtual void OnMeshPaintDefaultTextureCleared(const UMaterialExpressionTextureBase& Expression) override
	{
		ClearedMeshPaintDefaults.Add(&Expression);
	}
	virtual void OnNumericParameterDefaultChanged(UMaterialExpression&, EMaterialParameterType, FName, const UE::Shader::FValue&) override {}
	virtual void ReconstructExpressionGraphNode(UMaterialExpression&) override { ++NumReconstructedNodes; }
	virtual void RecreateExpressionGraphNode(UMaterialExpression&) override { ++NumRecreatedNodes; }
	virtual void RemapExpressionGraphPins(UMaterialExpression&, TConstArrayView<int32> OldToNewPin, bool bInputPins, bool bOutputPins) override
	{
		PinRemaps.Add({ TArray<int32>(OldToNewPin), bInputPins, bOutputPins });
	}
	virtual void RenameCompositeGraph(UMaterialExpression&, const FString& Name) override { CompositeGraphNames.Add(Name); }
	// Acts as if every expression has a node.
	virtual void EditExpressionGraphNodes(UMaterial&, TConstArrayView<UMaterialExpression*> Expressions, TFunctionRef<void()> Edit) override
	{
		Edit();
		RebuiltNodes.Append(Expressions);
	}
	virtual void RefreshExpressionPropertyPin(UMaterialExpression&, FName PropertyName) override { RefreshedPropertyPins.Add(PropertyName); }
	virtual void RefreshExpressionGraphNode(UMaterialExpression&) override { ++NumRefreshedNodes; }
	virtual void ForcePropertyWindowRebuild(UObject&) override { ++NumPropertyWindowRebuilds; }
	virtual bool IsMaterialCacheExpressionNonUVDerived(const UMaterialExpression&, uint64&) const override { return false; }
	virtual UTexture* GetDefaultTexture() const override { return DefaultTexture; }
	virtual UTexture* GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture Kind) override
	{
		ExpressionDefaultTextureKinds.Add(Kind);
		if (Kind == EMaterialExpressionDefaultTexture::VolumeTexture)
		{
			return ExpressionDefaultVolumeTexture;
		}
		return Kind == EMaterialExpressionDefaultTexture::TextureCube ? ExpressionDefaultTextureCube : ExpressionDefaultTexture2D;
	}
	virtual void LoadMaterialExpressionDefaultTextures() override {}
	virtual bool TranslateMaterialToHLSLLegacy(const FTranslateMaterialParams& Params, FMaterialCompilationOutput&, TRefCountPtr<FSharedShaderCompilerEnvironment>&, bool& bOutWasCacheHit) override
	{
		++NumLegacyTranslations;
		bLastLegacyUsedNewHLSLGenerator = Params.ShaderMapId && Params.ShaderMapId->bUsingNewHLSLGenerator;
		bOutWasCacheHit = false;
		return bLegacyTranslationSucceeds;
	}
	virtual void ReorderMaterialAttributeInputs(UMaterial&) override { LoadSteps.Add(TEXT("Reorder")); }
	virtual void ApplyPostPropagateFixups(UMaterial&) override { LoadSteps.Add(TEXT("PostPropagate")); }
	virtual bool FixFeatureLevelNodesForSM6(TConstArrayView<TObjectPtr<UMaterialExpression>>) override { LoadSteps.Add(TEXT("SM6")); return false; }
	virtual bool IsRefractionPinPluggedIn(UMaterial&) override { LoadSteps.Add(TEXT("Refraction")); return false; }
	virtual void UpdateSubstratePropertyConnectedMask(UMaterialEditorOnlyData&, FMaterialCachedExpressionData&) override { LoadSteps.Add(TEXT("Substrate")); }

private:
	uint64 FakeContextStorage = 0;
};

} // namespace UE::MaterialBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
