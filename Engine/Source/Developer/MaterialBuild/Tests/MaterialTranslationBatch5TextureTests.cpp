// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The texture property, streaming info, mesh paint, runtime virtual texture and sparse volume texture expressions,
// which a cooker without Engine loads. The test program has no Engine, so the translations that need it report an error.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialBuildTestEngineHost.h"
#include "MaterialCachedData.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/MaterialExposedTextureProperty.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionMeshPaintTextureCoordinateIndex.h"
#include "Materials/MaterialExpressionMeshPaintTextureObject.h"
#include "Materials/MaterialExpressionMeshPaintTextureReplace.h"
#include "Materials/MaterialExpressionRecordTextureStreamingInfo.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureCustomData.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSample.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSampleParameter.h"
#include "Materials/MaterialExpressionSparseVolumeTextureBase.h"
#include "Materials/MaterialExpressionSparseVolumeTextureObject.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureProperty.h"
#include "Misc/ScopeExit.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"
#include "VT/RuntimeVirtualTexture.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	FString B5Caption(UMaterialExpression* Expression)
	{
		TArray<FString> Captions;
		Expression->GetCaption(Captions);
		return FString::Join(Captions, TEXT(" "));
	}
}

// Saved materials and config name the classes and the enum by their /Script/Engine paths.
TEST_CASE("MaterialBuild::Batch5Texture::The classes keep their Engine paths", "[MaterialBuild][Batch5Texture]")
{
	CHECK(UMaterialExpressionTextureProperty::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionTextureProperty"));
	CHECK(UMaterialExpressionRecordTextureStreamingInfo::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionRecordTextureStreamingInfo"));
	CHECK(UMaterialExpressionMeshPaintTextureCoordinateIndex::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionMeshPaintTextureCoordinateIndex"));
	CHECK(UMaterialExpressionMeshPaintTextureObject::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionMeshPaintTextureObject"));
	CHECK(UMaterialExpressionMeshPaintTextureReplace::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionMeshPaintTextureReplace"));
	CHECK(UMaterialExpressionRuntimeVirtualTextureSample::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionRuntimeVirtualTextureSample"));
	CHECK(UMaterialExpressionRuntimeVirtualTextureSampleParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionRuntimeVirtualTextureSampleParameter"));
	CHECK(UMaterialExpressionRuntimeVirtualTextureCustomData::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionRuntimeVirtualTextureCustomData"));
	CHECK(UMaterialExpressionSparseVolumeTextureBase::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSparseVolumeTextureBase"));
	CHECK(UMaterialExpressionSparseVolumeTextureObject::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSparseVolumeTextureObject"));
	CHECK(UMaterialExpressionSparseVolumeTextureObjectParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSparseVolumeTextureObjectParameter"));
	CHECK(UMaterialExpressionSparseVolumeTextureSample::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSparseVolumeTextureSample"));
	CHECK(UMaterialExpressionSparseVolumeTextureSampleParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSparseVolumeTextureSampleParameter"));

	const UEnum* PropertyEnum = StaticEnum<EMaterialExposedTextureProperty>();
	REQUIRE(PropertyEnum != nullptr);
	CHECK(PropertyEnum->GetPathName() == TEXT("/Script/Engine.EMaterialExposedTextureProperty"));
}

TEST_CASE("MaterialBuild::Batch5Texture::The texture property caption names the property", "[MaterialBuild][Batch5Texture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionTextureProperty* Property = AddExpression<UMaterialExpressionTextureProperty>(*Material);

	const UEnum* PropertyEnum = StaticEnum<EMaterialExposedTextureProperty>();
	REQUIRE(PropertyEnum != nullptr);
	for (const EMaterialExposedTextureProperty Value : { TMTM_TextureSize, TMTM_TexelSize, TMTM_ResidentTextureSize })
	{
		Property->Property = Value;
		CHECK(B5Caption(Property) == PropertyEnum->GetDisplayNameTextByValue(Value).ToString());
	}

	// It has the one texture input, and the one output with no name.
	CHECK(Property->GetInput(0) == &Property->TextureObject);
	CHECK(Property->GetInput(1) == nullptr);
	CHECK(Property->Outputs.Num() == 1);
}

TEST_CASE("MaterialBuild::Batch5Texture::The sparse volume texture and mesh paint nodes start with their default inputs and outputs", "[MaterialBuild][Batch5Texture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSparseVolumeTextureSample* SampleExpression = AddExpression<UMaterialExpressionSparseVolumeTextureSample>(*Material);
	UMaterialExpression* Sample = SampleExpression;
	CHECK(Sample->GetInput(0) == &SampleExpression->Coordinates);
	CHECK(Sample->GetInput(1) == &SampleExpression->TextureObject);
	CHECK(Sample->GetOutputValueType(0) == MCT_Float);
	CHECK(Sample->GetOutputValueType(1) == MCT_Float);

	// The mip input is there only when the mip value mode takes one.
	CHECK(SampleExpression->MipValueMode == TMVM_None);
	CHECK(Sample->GetInput(2) == nullptr);
	SampleExpression->MipValueMode = TMVM_MipLevel;
	CHECK(Sample->GetInput(2) == &SampleExpression->MipValue);

	UMaterialExpressionMeshPaintTextureObject* Object = AddExpression<UMaterialExpressionMeshPaintTextureObject>(*Material);
	CHECK(Object->GetInput(0) == nullptr);
	CHECK_FALSE(B5Caption(Object).IsEmpty());
	CHECK_FALSE(B5Caption(AddExpression<UMaterialExpressionMeshPaintTextureReplace>(*Material)).IsEmpty());
	CHECK_FALSE(B5Caption(AddExpression<UMaterialExpressionMeshPaintTextureCoordinateIndex>(*Material)).IsEmpty());
	CHECK_FALSE(B5Caption(AddExpression<UMaterialExpressionRecordTextureStreamingInfo>(*Material)).IsEmpty());
	CHECK(B5Caption(AddExpression<UMaterialExpressionRuntimeVirtualTextureCustomData>(*Material)) == TEXT("RuntimeVirtualTextureCustomData"));
}

// The runtime virtual texture, the sparse volume texture and the mesh paint texture are translated by Engine only. Without it the
// default translator reports them unavailable, and each of these materials reaches it, with a texture bound where the node takes one.
TEST_CASE("MaterialBuild::Batch5Texture::The samples that need Engine report them unavailable without it", "[MaterialBuild][Batch5Texture]")
{
	const auto RequireUnavailable = [](UMaterial& Material, UMaterialExpression* Expression, TFunctionRef<FExpressionInput&(UMaterial&)> Input, const TCHAR* Message)
	{
		Input(Material).Connect(0, Expression);
		const FTranslation Translation = Translate(Material);
		INFO(Translation.AllErrors());
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.AllErrors().Contains(Message));
	};

	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionRuntimeVirtualTextureSample* Sample = AddExpression<UMaterialExpressionRuntimeVirtualTextureSample>(*Material);
		Sample->VirtualTexture = NewObject<URuntimeVirtualTexture>(GetTransientPackage());
		Sample->MaterialType = Sample->VirtualTexture->GetMaterialType();
		RequireUnavailable(*Material, Sample, [](UMaterial& M) -> FExpressionInput& { return M.GetEditorOnlyData()->BaseColor; }, TEXT("Runtime virtual texture samples are not available"));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionSparseVolumeTextureSample* Sample = AddExpression<UMaterialExpressionSparseVolumeTextureSample>(*Material);
		Sample->SparseVolumeTexture = NewObject<USparseVolumeTextureFrame>(GetTransientPackage());
		RequireUnavailable(*Material, Sample, [](UMaterial& M) -> FExpressionInput& { return M.GetEditorOnlyData()->Roughness; }, TEXT("Sparse volume texture samples are not available"));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		RequireUnavailable(*Material, AddExpression<UMaterialExpressionMeshPaintTextureObject>(*Material), [](UMaterial& M) -> FExpressionInput& { return M.GetEditorOnlyData()->BaseColor; }, TEXT("Virtual textures and material caches are not available"));
	}
}

// An analysis that only keeps the data the expression fills.
class FRecordingAnalysis final : public IMaterialCachedExpressionAnalysis
{
public:
	virtual FMaterialCachedExpressionData& GetData() override { return Data; }
	virtual EMaterialParameterAssociation GetAssociation() const override { return GlobalParameter; }
	virtual int32 GetParameterIndex() const override { return INDEX_NONE; }
	virtual void AddParameter(const FMaterialParameterInfo&, const FMaterialParameterMetadata&, UMaterialExpression&) override {}
	virtual void AnalyzeFunction(UMaterialFunctionInterface*) override {}
	virtual void AnalyzeLayerFunctions(const FMaterialLayersFunctions&) override {}
	virtual const FMaterialLayersFunctions* GetLayerOverrides() const override { return nullptr; }
	virtual bool ShouldUpdateFunctionExpressions() const override { return false; }

	FMaterialCachedExpressionData Data;
};

TEST_CASE("MaterialBuild::Batch5Texture::The mesh paint texture marks the cached data", "[MaterialBuild][Batch5Texture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionMeshPaintTextureObject* Object = AddExpression<UMaterialExpressionMeshPaintTextureObject>(*Material);
	FRecordingAnalysis Analysis;
	CHECK_FALSE(Analysis.Data.bHasMeshPaintTexture);
	Object->AnalyzeCachedData(Analysis);
	CHECK(Analysis.Data.bHasMeshPaintTexture);
}

// Whether the shader platform supports the mesh paint texture decides which branch is emitted; the default input is in either.
TEST_CASE("MaterialBuild::Batch5Texture::The mesh paint replace translates with its default input", "[MaterialBuild][Batch5Texture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionMeshPaintTextureReplace* Replace = AddExpression<UMaterialExpressionMeshPaintTextureReplace>(*Material);
	UMaterialExpressionConstant* Default = AddExpression<UMaterialExpressionConstant>(*Material);
	Default->R = 0.25f;
	UMaterialExpressionConstant* Painted = AddExpression<UMaterialExpressionConstant>(*Material);
	Painted->R = 0.75f;
	Replace->Default.Connect(0, Default);
	Replace->MeshPaintTexture.Connect(0, Painted);
	Material->GetEditorOnlyData()->Roughness.Connect(0, Replace);
	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	REQUIRE(Translation.bSucceeded);
	CHECK(Translation.MaterialSource.Contains(TEXT("0.25")));
}

// Catches a texture property that stops reporting its texture, so a changed texture would not recompile the material.
TEST_CASE("MaterialBuild::Batch5Texture::The texture property reports the texture of its input", "[MaterialBuild][Batch5Texture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionTextureProperty* Property = AddExpression<UMaterialExpressionTextureProperty>(*Material);
	TArray<UTexture*> Textures;

	// Nothing connected, and a texture object without a texture, force no recompile.
	Property->GetTexturesForceMaterialRecompile(Textures);
	CHECK(Textures.IsEmpty());
	CHECK(Property->GetTexturesForceMaterialRecompileHash() == 0);
	UMaterialExpressionTextureObject* Object = AddExpression<UMaterialExpressionTextureObject>(*Material);
	Property->TextureObject.Connect(0, Object);
	Property->GetTexturesForceMaterialRecompile(Textures);
	CHECK(Textures.IsEmpty());
	CHECK(Property->GetTexturesForceMaterialRecompileHash() == 0);

	// With a texture, the property reports it and hashes its material type.
	const TStrongObjectPtr<UTexture2D> Texture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
	Object->Texture = Texture.Get();
	Property->GetTexturesForceMaterialRecompile(Textures);
	REQUIRE(Textures.Num() == 1);
	CHECK(Textures[0] == Texture.Get());
	CHECK(Property->GetTexturesForceMaterialRecompileHash() != 0);
}

// Catches a sample whose pins, feedback option or settings no longer follow the mip mode and the virtual texture it is set to.
TEST_CASE("MaterialBuild::Batch5Texture::The runtime virtual texture sample follows its texture and mip mode", "[MaterialBuild][Batch5Texture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionRuntimeVirtualTextureSample* Sample = AddExpression<UMaterialExpressionRuntimeVirtualTextureSample>(*Material);
	UMaterialExpression* Base = Sample;

	// The inputs depend on the mip value mode.
	Sample->MipValueMode = RVTMVM_None;
	CHECK(Base->GetInput(0) == &Sample->Coordinates);
	CHECK(Base->GetInput(1) == &Sample->WorldPosition);
	CHECK(Base->GetInput(2) == nullptr);
	for (const ERuntimeVirtualTextureMipValueMode Mode : { RVTMVM_MipLevel, RVTMVM_MipBias })
	{
		Sample->MipValueMode = Mode;
		CHECK(Base->GetInput(2) == &Sample->MipValue);
		CHECK(Base->GetInput(3) == nullptr);
	}
	for (const ERuntimeVirtualTextureMipValueMode Mode : { RVTMVM_DerivativeUV, RVTMVM_DerivativeWorld })
	{
		Sample->MipValueMode = Mode;
		CHECK(Base->GetInput(2) == &Sample->DDX);
		CHECK(Base->GetInput(3) == &Sample->DDY);
	}
	Sample->MipValueMode = RVTMVM_MipLevel;
	CHECK(Base->GetInputName(2) == FName(TEXT("Mip Level")));
	Sample->MipValueMode = RVTMVM_DerivativeWorld;
	CHECK(Base->GetInputName(2) == FName(TEXT("DDX (World)")));
	CHECK(Base->GetInputName(3) == FName(TEXT("DDY (World)")));

	// The feedback can be turned off only in the mip level mode.
	const FProperty* Feedback = Sample->GetClass()->FindPropertyByName(TEXT("bEnableFeedback"));
	REQUIRE(Feedback != nullptr);
	Sample->MipValueMode = RVTMVM_MipBias;
	CHECK_FALSE(Base->CanEditChange(Feedback));
	Sample->MipValueMode = RVTMVM_MipLevel;
	CHECK(Base->CanEditChange(Feedback));

	// The address mode picks the sampler source.
	Sample->TextureAddressMode = RVTTA_Clamp;
	CHECK(Sample->GetSamplerSourceMode() == SSM_Clamp_WorldGroupSettings);
	Sample->TextureAddressMode = RVTTA_Wrap;
	CHECK(Sample->GetSamplerSourceMode() == SSM_Wrap_WorldGroupSettings);

	// The settings that depend on the texture change once, and the texture is the one the node references.
	CHECK_FALSE(Sample->InitVirtualTextureDependentSettings());
	URuntimeVirtualTexture* VirtualTexture = NewObject<URuntimeVirtualTexture>(GetTransientPackage());
	Sample->VirtualTexture = VirtualTexture;
	Sample->MaterialType = VirtualTexture->GetMaterialType() == ERuntimeVirtualTextureMaterialType::BaseColor ? ERuntimeVirtualTextureMaterialType::WorldHeight : ERuntimeVirtualTextureMaterialType::BaseColor;
	CHECK(Sample->InitVirtualTextureDependentSettings());
	CHECK(Sample->MaterialType == VirtualTexture->GetMaterialType());
	CHECK_FALSE(Sample->InitVirtualTextureDependentSettings());
	CHECK(Base->GetReferencedTexture() == VirtualTexture);
}

// Catches a sparse volume texture object or parameter that no longer builds the texture its sample reads.
TEST_CASE("MaterialBuild::Batch5Texture::The sparse volume texture objects feed the sample", "[MaterialBuild][Batch5Texture]")
{
	USparseVolumeTexture* Volume = NewObject<USparseVolumeTextureFrame>(GetTransientPackage());
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionSparseVolumeTextureObject* Object = AddExpression<UMaterialExpressionSparseVolumeTextureObject>(*Material);
	UMaterialExpressionSparseVolumeTextureObjectParameter* Parameter = AddExpression<UMaterialExpressionSparseVolumeTextureObjectParameter>(*Material);
	CHECK_FALSE(B5Caption(Object).IsEmpty());
	CHECK_FALSE(B5Caption(Parameter).IsEmpty());
	CHECK(B5Caption(Parameter).Contains(TEXT("Param")));
	CHECK(static_cast<UMaterialExpression*>(Object)->GetOutputValueType(0) == static_cast<UMaterialExpression*>(Parameter)->GetOutputValueType(0));

	Object->SparseVolumeTexture = Volume;
	Parameter->SparseVolumeTexture = Volume;
	Parameter->ParameterName = TEXT("Smoke");
	for (UMaterialExpressionSparseVolumeTextureBase* Source : { static_cast<UMaterialExpressionSparseVolumeTextureBase*>(Object), static_cast<UMaterialExpressionSparseVolumeTextureBase*>(Parameter) })
	{
		UMaterialExpressionSparseVolumeTextureSample* Sample = AddExpression<UMaterialExpressionSparseVolumeTextureSample>(*Material);
		Sample->TextureObject.Connect(0, Source);
		Material->GetEditorOnlyData()->Roughness.Connect(0, Sample);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.AllErrors().Contains(TEXT("Sparse volume texture samples are not available")));
	}
}

// Catches a lost export or name match of SetParameterValue, which material instances call.
TEST_CASE("MaterialBuild::Batch5Texture::The virtual texture parameters take a value by their name", "[MaterialBuild][Batch5Texture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionRuntimeVirtualTextureSampleParameter* RVT = AddExpression<UMaterialExpressionRuntimeVirtualTextureSampleParameter>(*Material);
	RVT->ParameterName = TEXT("Landscape");
	URuntimeVirtualTexture* VirtualTexture = NewObject<URuntimeVirtualTexture>(GetTransientPackage());
	CHECK_FALSE(RVT->SetParameterValue(TEXT("Other"), VirtualTexture, EMaterialExpressionSetParameterValueFlags::None));
	CHECK(RVT->VirtualTexture == nullptr);
	CHECK(RVT->SetParameterValue(TEXT("Landscape"), VirtualTexture, EMaterialExpressionSetParameterValueFlags::None));
	CHECK(RVT->VirtualTexture == VirtualTexture);

	UMaterialExpressionSparseVolumeTextureSampleParameter* SVT = AddExpression<UMaterialExpressionSparseVolumeTextureSampleParameter>(*Material);
	SVT->ParameterName = TEXT("Smoke");
	USparseVolumeTexture* Volume = NewObject<USparseVolumeTextureFrame>(GetTransientPackage());
	CHECK_FALSE(SVT->SetParameterValue(TEXT("Other"), Volume, EMaterialExpressionSetParameterValueFlags::None));
	CHECK(SVT->SparseVolumeTexture == nullptr);
	CHECK(SVT->SetParameterValue(TEXT("Smoke"), Volume, EMaterialExpressionSetParameterValueFlags::None));
	CHECK(SVT->SparseVolumeTexture == Volume);
}

TEST_CASE("MaterialBuild::Batch5Texture::Changing the mip value mode rebuilds the graph node", "[MaterialBuild][Batch5Texture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpression* Expressions[] = {
		AddExpression<UMaterialExpressionRuntimeVirtualTextureSample>(*Material),
		AddExpression<UMaterialExpressionSparseVolumeTextureSample>(*Material),
	};

	FRecordingHost Recording;
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	for (UMaterialExpression* Expression : Expressions)
	{
		const int32 Before = Recording.NumReconstructedNodes;
		const FProperty* Mode = Expression->GetClass()->FindPropertyByName(TEXT("MipValueMode"));
		REQUIRE(Mode != nullptr);
		FPropertyChangedEvent Changed(const_cast<FProperty*>(Mode));
		Expression->PostEditChangeProperty(Changed);
		CHECK(Recording.NumReconstructedNodes == Before + 1);
	}
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
