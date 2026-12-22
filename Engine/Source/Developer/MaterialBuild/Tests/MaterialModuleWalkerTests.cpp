// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Engine/Texture2D.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionGIReplace.h"
#include "Materials/MaterialExpressionIf.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionLoop.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialInterface.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "TestHarness.h"

namespace UE::MaterialBuild::Tests::Translation
{

static TStrongObjectPtr<UTexture2D> NewWalkerTestTexture()
{
	TStrongObjectPtr<UTexture2D> Texture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
	Texture->SRGB = true;
	return Texture;
}

static UMaterialExpressionTextureSample* AddWalkerTextureSample(UMaterial& Material, UTexture* Texture)
{
	UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(Material);
	Sample->Texture = Texture;
	Sample->SamplerType = SAMPLERTYPE_Color;
	return Sample;
}

static bool BuildWalkerModule(UMaterial& Material, MIR::FModule& OutModule)
{
	Material.UpdateCachedExpressionData();

	FMaterialResource Resource;
	Resource.SetMaterial(&Material, nullptr, SP_PCD3D_SM6, EMaterialQualityLevel::High);

	FStaticParameterSet StaticParameters;
	Resource.GetStaticParameterSet(StaticParameters);

	FTranslateMaterialParams Params;
	Params.Material = &Resource;
	Params.FeatureLevel = ERHIFeatureLevel::SM6;
	Params.QualityLevel = EMaterialQualityLevel::High;
	Params.StaticParameters = &StaticParameters;

	return MaterialTranslation::BuildMaterialToMIR(Params, OutModule);
}

static bool PropertyReferencesTexture(const MIR::FModule& Module, EMaterialProperty Property, const UTexture* Texture)
{
	return MaterialTranslation::IsTextureReferencedByProperty(Module, Property, Texture);
}

TEST_CASE("MaterialBuild::ModuleWalker::Single build answers queries for pixel and vertex properties", "[MaterialBuild][ModuleWalker]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UTexture2D> BaseColorTex = NewWalkerTestTexture();
	const TStrongObjectPtr<UTexture2D> EmissiveTex = NewWalkerTestTexture();
	const TStrongObjectPtr<UTexture2D> WpoTex = NewWalkerTestTexture();
	const TStrongObjectPtr<UTexture2D> CustomUvTex = NewWalkerTestTexture();
	const TStrongObjectPtr<UTexture2D> UnusedTex = NewWalkerTestTexture();

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->NumCustomizedUVs = 1;

	Material->GetEditorOnlyData()->BaseColor.Connect(0, AddWalkerTextureSample(*Material, BaseColorTex.Get()));
	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, AddWalkerTextureSample(*Material, EmissiveTex.Get()));
	Material->GetEditorOnlyData()->WorldPositionOffset.Connect(0, AddWalkerTextureSample(*Material, WpoTex.Get()));
	Material->GetEditorOnlyData()->CustomizedUVs[0].Connect(0, AddWalkerTextureSample(*Material, CustomUvTex.Get()));

	MIR::FModule Module;
	REQUIRE(BuildWalkerModule(*Material, Module));

	CHECK(PropertyReferencesTexture(Module, MP_BaseColor, BaseColorTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_BaseColor, EmissiveTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_BaseColor, WpoTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_BaseColor, UnusedTex.Get()));

	CHECK(PropertyReferencesTexture(Module, MP_EmissiveColor, EmissiveTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_EmissiveColor, BaseColorTex.Get()));

	CHECK(PropertyReferencesTexture(Module, MP_WorldPositionOffset, WpoTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_WorldPositionOffset, BaseColorTex.Get()));

	CHECK(PropertyReferencesTexture(Module, MP_CustomizedUVs0, CustomUvTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_CustomizedUVs0, BaseColorTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_CustomizedUVs1, CustomUvTex.Get()));

	CHECK_FALSE(PropertyReferencesTexture(Module, MP_Roughness, BaseColorTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_BaseColor, nullptr));
}

TEST_CASE("MaterialBuild::ModuleWalker::Walks through material functions and dynamic branches", "[MaterialBuild][ModuleWalker]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UTexture2D> FuncTex = NewWalkerTestTexture();
	const TStrongObjectPtr<UTexture2D> BranchTexA = NewWalkerTestTexture();
	const TStrongObjectPtr<UTexture2D> BranchTexB = NewWalkerTestTexture();

	const TStrongObjectPtr<UMaterialFunction> Function = NewFunction(TEXT("WalkerTestFunction"));
	UMaterialExpressionTextureSample* FuncSample = AddExpression<UMaterialExpressionTextureSample>(*Function);
	FuncSample->Texture = FuncTex.Get();
	FuncSample->SamplerType = SAMPLERTYPE_Color;
	UMaterialExpressionFunctionOutput* FuncOutput = AddExpression<UMaterialExpressionFunctionOutput>(*Function);
	FuncOutput->A.Connect(0, FuncSample);

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
	Call->SetMaterialFunction(Function.Get());
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Call);

	UMaterialExpressionScalarParameter* CondParam = AddExpression<UMaterialExpressionScalarParameter>(*Material);
	CondParam->ParameterName = TEXT("Cond");
	UMaterialExpressionConstant* Threshold = AddExpression<UMaterialExpressionConstant>(*Material);
	Threshold->R = 0.5f;
	UMaterialExpressionIf* IfExpr = AddExpression<UMaterialExpressionIf>(*Material);
	IfExpr->A.Connect(0, CondParam);
	IfExpr->B.Connect(0, Threshold);
	IfExpr->AGreaterThanB.Connect(0, AddWalkerTextureSample(*Material, BranchTexA.Get()));
	IfExpr->ALessThanB.Connect(0, AddWalkerTextureSample(*Material, BranchTexB.Get()));
	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, IfExpr);

	MIR::FModule Module;
	REQUIRE(BuildWalkerModule(*Material, Module));

	CHECK(PropertyReferencesTexture(Module, MP_BaseColor, FuncTex.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_BaseColor, BranchTexA.Get()));

	CHECK(PropertyReferencesTexture(Module, MP_EmissiveColor, BranchTexA.Get()));
	CHECK(PropertyReferencesTexture(Module, MP_EmissiveColor, BranchTexB.Get()));
	CHECK_FALSE(PropertyReferencesTexture(Module, MP_EmissiveColor, FuncTex.Get()));
}

TEST_CASE("MaterialBuild::ModuleWalker::Stops early and tolerates empty modules", "[MaterialBuild][ModuleWalker]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	MIR::FModule EmptyModule;
	CHECK(MaterialTranslation::FindPropertyOutput(EmptyModule, MP_BaseColor) == nullptr);
	CHECK_FALSE(PropertyReferencesTexture(EmptyModule, MP_BaseColor, nullptr));

	const TStrongObjectPtr<UTexture2D> Texture = NewWalkerTestTexture();
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->GetEditorOnlyData()->BaseColor.Connect(0, AddWalkerTextureSample(*Material, Texture.Get()));

	MIR::FModule Module;
	REQUIRE(BuildWalkerModule(*Material, Module));

	MIR::EStage FoundStage = MIR::Stage_Vertex;
	CHECK(MaterialTranslation::FindPropertyOutput(Module, MP_BaseColor, &FoundStage) != nullptr);
	CHECK(FoundStage == MIR::Stage_Pixel);

	int32 VisitCount = 0;
	MaterialTranslation::WalkMaterialProperty(Module, MP_BaseColor, [&VisitCount](const MIR::FValue*, MIR::EStage)
	{
		++VisitCount;
		return false;
	});
	CHECK(VisitCount == 1);
}

TEST_CASE("MaterialBuild::ModuleAnalysis::Reports texcoords, texture samples, runtime switches, and transforms", "[MaterialBuild][ModuleWalker][ModuleAnalysis]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UTexture2D> Texture = NewWalkerTestTexture();
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	// BaseColor: TextureSample with UV2 -> texcoord 2, 1 PS sample, no vertex data.
	UMaterialExpressionTextureCoordinate* Uv2 = AddExpression<UMaterialExpressionTextureCoordinate>(*Material);
	Uv2->CoordinateIndex = 2;
	UMaterialExpressionTextureSample* Sample = AddWalkerTextureSample(*Material, Texture.Get());
	Sample->Coordinates.Connect(0, Uv2);
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Sample);

	// Specular: CustomPrimitiveData scalar parameter -> bUsesCustomPrimitiveData.
	UMaterialExpressionScalarParameter* CustomPrim = AddExpression<UMaterialExpressionScalarParameter>(*Material);
	CustomPrim->ParameterName = TEXT("CustomPrimParam");
	CustomPrim->bUseCustomPrimitiveData = true;
	CustomPrim->PrimitiveDataIndex = 0;
	Material->GetEditorOnlyData()->Specular.Connect(0, CustomPrim);

	// AmbientOcclusion: Transform Local -> World -> bUsesCoordinateTransform.
	UMaterialExpressionConstant* ConstOne = AddExpression<UMaterialExpressionConstant>(*Material);
	ConstOne->R = 1.0f;
	UMaterialExpressionTransform* TransformExpr = AddExpression<UMaterialExpressionTransform>(*Material);
	TransformExpr->TransformSourceType = TRANSFORMSOURCE_Local;
	TransformExpr->TransformType = TRANSFORM_World;
	TransformExpr->Input.Connect(0, ConstOne);
	Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, TransformExpr);

	// EmissiveColor: GIReplace with UV0 on Default and UV3 on DynamicIndirect.
	UMaterialExpressionTextureCoordinate* Uv0 = AddExpression<UMaterialExpressionTextureCoordinate>(*Material);
	Uv0->CoordinateIndex = 0;
	UMaterialExpressionTextureCoordinate* Uv3 = AddExpression<UMaterialExpressionTextureCoordinate>(*Material);
	Uv3->CoordinateIndex = 3;
	UMaterialExpressionGIReplace* GiReplace = AddExpression<UMaterialExpressionGIReplace>(*Material);
	GiReplace->Default.Connect(0, Uv0);
	GiReplace->DynamicIndirect.Connect(0, Uv3);
	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, GiReplace);

	MIR::FModule Module;
	REQUIRE(BuildWalkerModule(*Material, Module));

	FMaterialAnalysisResult Result;
	MaterialTranslation::FMaterialPrimitiveDataUsage PrimData;

	MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, Result, &PrimData);
	REQUIRE(Result.TextureCoordinates.Num() == 3);
	CHECK_FALSE(Result.TextureCoordinates[0]);
	CHECK_FALSE(Result.TextureCoordinates[1]);
	CHECK(Result.TextureCoordinates[2]);
	CHECK(Result.EstimatedNumTextureSamplesPS == 1);
	CHECK_FALSE(Result.bRequiresVertexData);
	CHECK_FALSE(Result.bRequiresWorldPosition);
	CHECK_FALSE(PrimData.UsesAny());

	MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Specular, Result, &PrimData);
	CHECK(PrimData.bUsesCustomPrimitiveData);
	CHECK_FALSE(PrimData.bUsesLocalBounds);

	MaterialTranslation::AnalyzeMaterialProperty(Module, MP_AmbientOcclusion, Result, &PrimData);
	CHECK(PrimData.bUsesCoordinateTransform);

	MaterialTranslation::AnalyzeMaterialProperty(Module, MP_EmissiveColor, Result);
	REQUIRE(Result.TextureCoordinates.Num() == 4);
	CHECK(Result.TextureCoordinates[0]);
	CHECK(Result.TextureCoordinates[3]);

	const MaterialTranslation::FMaterialAnalysisOptions DefaultOnly{ .bDefaultRuntimeSwitchBranchesOnly = true };
	MaterialTranslation::AnalyzeMaterialProperty(Module, MP_EmissiveColor, Result, nullptr, DefaultOnly);
	REQUIRE(Result.TextureCoordinates.Num() == 1);
	CHECK(Result.TextureCoordinates[0]);
}

TEST_CASE("MaterialBuild::ModuleWalker::Walks loop init and body dependencies", "[MaterialBuild][ModuleWalker][ModuleAnalysis]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UTexture2D> InitTex = NewWalkerTestTexture();
	const TStrongObjectPtr<UTexture2D> BodyTex = NewWalkerTestTexture();
	const TStrongObjectPtr<UTexture2D> UnusedTex = NewWalkerTestTexture();

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionTextureSample* InitSample = AddWalkerTextureSample(*Material, InitTex.Get());
	UMaterialExpressionTextureCoordinate* BodyUv = AddExpression<UMaterialExpressionTextureCoordinate>(*Material);
	BodyUv->CoordinateIndex = 1;
	UMaterialExpressionTextureSample* BodySample = AddWalkerTextureSample(*Material, BodyTex.Get());
	BodySample->Coordinates.Connect(0, BodyUv);

	UMaterialExpressionLoop* Loop = AddExpression<UMaterialExpressionLoop>(*Material);
	Loop->ConstCount = 2;
	Loop->Init.Connect(0, InitSample);

	UMaterialExpressionLoopIteration* Iter = AddExpression<UMaterialExpressionLoopIteration>(*Material);
	Iter->SetLoop(Loop);

	UMaterialExpressionAdd* Accum = AddExpression<UMaterialExpressionAdd>(*Material);
	Accum->A.Connect(1, Iter);
	Accum->B.Connect(0, BodySample);
	Loop->Next.Connect(0, Accum);

	Material->GetEditorOnlyData()->BaseColor.Connect(0, Loop);

	MIR::FModule Module;
	REQUIRE(BuildWalkerModule(*Material, Module));

	CHECK(MaterialTranslation::IsTextureReferencedByProperty(Module, MP_BaseColor, InitTex.Get()));
	CHECK(MaterialTranslation::IsTextureReferencedByProperty(Module, MP_BaseColor, BodyTex.Get()));
	CHECK_FALSE(MaterialTranslation::IsTextureReferencedByProperty(Module, MP_BaseColor, UnusedTex.Get()));

	FMaterialAnalysisResult Result;
	MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, Result);
	REQUIRE(Result.TextureCoordinates.Num() == 2);
	CHECK(Result.TextureCoordinates[0]);
	CHECK(Result.TextureCoordinates[1]);
	CHECK(Result.EstimatedNumTextureSamplesPS == 2);
}

TEST_CASE("MaterialBuild::ModuleAnalysis::Handles LocalPosition, CustomizedUV, and MaterialAttributes", "[MaterialBuild][ModuleWalker][ModuleAnalysis]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	// 1. Default LocalPosition (IncludeOffsets) and CustomizedUV0 driven by LocalPosition.
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		Material->NumCustomizedUVs = 1;

		UMaterialExpressionLocalPosition* LocalPos = AddExpression<UMaterialExpressionLocalPosition>(*Material);
		Material->GetEditorOnlyData()->BaseColor.Connect(0, LocalPos);

		UMaterialExpressionLocalPosition* CustomUvPos = AddExpression<UMaterialExpressionLocalPosition>(*Material);
		Material->GetEditorOnlyData()->CustomizedUVs[0].Connect(0, CustomUvPos);
		UMaterialExpressionTextureCoordinate* Uv0 = AddExpression<UMaterialExpressionTextureCoordinate>(*Material);
		Uv0->CoordinateIndex = 0;
		Material->GetEditorOnlyData()->Normal.Connect(0, Uv0);

		MIR::FModule Module;
		REQUIRE(BuildWalkerModule(*Material, Module));

		// Standard profile (bCompatibilityMode = false): CustomizedUVs are traversed, and LocalPosition(IncludeOffsets) sets vertex data without world position.
		FMaterialModuleData::Get(Module).bCompatibilityMode = false;

		FMaterialAnalysisResult LocalPosModernResult;
		MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, LocalPosModernResult);
		CHECK(LocalPosModernResult.bRequiresVertexData);
		CHECK_FALSE(LocalPosModernResult.bRequiresWorldPosition);

		FMaterialAnalysisResult CustomUvModernResult;
		MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Normal, CustomUvModernResult);
		CHECK(CustomUvModernResult.bRequiresVertexData);

		// Compatibility profile (bCompatibilityMode = true): legacy parity (no CustomizedUV traversal; pixel LocalPosition marks bRequiresWorldPosition).
		FMaterialModuleData::Get(Module).bCompatibilityMode = true;

		FMaterialAnalysisResult LocalPosCompatResult;
		MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, LocalPosCompatResult);
		CHECK(LocalPosCompatResult.bRequiresVertexData);
		CHECK(LocalPosCompatResult.bRequiresWorldPosition);

		FMaterialAnalysisResult CustomUvCompatResult;
		MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Normal, CustomUvCompatResult);
		CHECK_FALSE(CustomUvCompatResult.bRequiresVertexData);
	}

	// 2. IsTextureReferencedByProperty(MP_MaterialAttributes, ...) checks concrete properties.
	{
		const TStrongObjectPtr<UTexture2D> AttrTex = NewWalkerTestTexture();
		const TStrongObjectPtr<UTexture2D> UnusedTex = NewWalkerTestTexture();
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		Material->bUseMaterialAttributes = true;

		UMaterialExpressionMakeMaterialAttributes* MakeAttrs = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Material);
		MakeAttrs->BaseColor.Connect(0, AddWalkerTextureSample(*Material, AttrTex.Get()));
		Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, MakeAttrs);

		MIR::FModule Module;
		REQUIRE(BuildWalkerModule(*Material, Module));

		CHECK(MaterialTranslation::IsTextureReferencedByProperty(Module, MP_MaterialAttributes, AttrTex.Get()));
		CHECK_FALSE(MaterialTranslation::IsTextureReferencedByProperty(Module, MP_MaterialAttributes, UnusedTex.Get()));
	}
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
