// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/Texture2D.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionActorPositionWS.h"
#include "Materials/MaterialExpressionBounds.h"
#include "Materials/MaterialExpressionClearCoatNormalCustomOutput.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionGIReplace.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionObjectBounds.h"
#include "Materials/MaterialExpressionObjectOrientation.h"
#include "Materials/MaterialExpressionObjectPositionWS.h"
#include "Materials/MaterialExpressionObjectRadius.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionRayTracingQualitySwitch.h"
#include "Materials/MaterialExpressionReflectionCapturePassSwitch.h"
#include "Materials/MaterialExpressionShadingModel.h"
#include "Materials/MaterialExpressionShadowReplace.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureProperty.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialInstanceBuildData.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "Materials/MaterialInterfaceBuildData.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "Misc/App.h"
#include "RHIGlobals.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace MaterialModuleWalkerTests
{
	template <typename ExpressionType>
	static ExpressionType* AddExpression(UMaterial& InOutMaterial)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&InOutMaterial);
		InOutMaterial.GetEditorOnlyData()->ExpressionCollection.Expressions.Add(Expression);
		Expression->Material = &InOutMaterial;
		return Expression;
	}

	static TStrongObjectPtr<UTexture2D> NewTestTexture()
	{
		TStrongObjectPtr<UTexture2D> Texture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
		Texture->SRGB = true;
		return Texture;
	}

	static UMaterialExpressionTextureSample* AddSample(UMaterial& Material, UTexture* Texture)
	{
		UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(Material);
		Sample->Texture = Texture;
		Sample->SamplerType = SAMPLERTYPE_Color;
		return Sample;
	}

	static bool BuildModule(UMaterialInterface& Material, MIR::FModule& OutModule)
	{
		return MaterialTranslation::BuildMaterialModule(Material, GMaxRHIShaderPlatform, OutModule, /*bForceRecompileIfMissing=*/true);
	}

	static bool PropertyReferencesTexture(const MIR::FModule& Module, EMaterialProperty Property, const UTexture* Texture)
	{
		bool bFound = false;
		MaterialTranslation::WalkMaterialProperty(Module, Property, [&Module, Texture, &bFound](const MIR::FValue* Value, MIR::EStage)
		{
			if (MaterialTranslation::GetReferencedTextureObject(Module, Value) == Texture)
			{
				bFound = true;
				return false;
			}
			return true;
		});
		return bFound;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialModuleWalkerTest, "System.Engine.Materials.ModuleWalker.IsTextureReferencedByProperty", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialModuleWalkerTest::RunTest(const FString& Parameters)
{
	using namespace MaterialModuleWalkerTests;

	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: this process cannot render."));
		return true;
	}

	const TStrongObjectPtr<UTexture2D> TexA = NewTestTexture();
	const TStrongObjectPtr<UTexture2D> TexB = NewTestTexture();
	const TStrongObjectPtr<UTexture2D> TexC = NewTestTexture();

	// 1. MakeMaterialAttributes component-level isolation (BaseColor vs EmissiveColor).
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bUseMaterialAttributes = true;

		UMaterialExpressionMakeMaterialAttributes* MakeAttr = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Material);
		MakeAttr->BaseColor.Connect(0, AddSample(*Material, TexA.Get()));
		MakeAttr->EmissiveColor.Connect(0, AddSample(*Material, TexB.Get()));
		Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, MakeAttr);
		Material->ForceRecompileForRendering();

		MIR::FModule Module;
		if (TestTrue(TEXT("MakeMaterialAttributes module builds once"), BuildModule(*Material, Module)))
		{
			TestTrue(TEXT("BaseColor references TexA through MakeMaterialAttributes"), PropertyReferencesTexture(Module, MP_BaseColor, TexA.Get()));
			TestFalse(TEXT("BaseColor does not reference TexB through MakeMaterialAttributes"), PropertyReferencesTexture(Module, MP_BaseColor, TexB.Get()));
			TestTrue(TEXT("EmissiveColor references TexB through MakeMaterialAttributes"), PropertyReferencesTexture(Module, MP_EmissiveColor, TexB.Get()));
			TestFalse(TEXT("EmissiveColor does not reference TexA through MakeMaterialAttributes"), PropertyReferencesTexture(Module, MP_EmissiveColor, TexA.Get()));
		}
	}

	// 2. Static switch resolution and MIC runtime texture parameter overrides.
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));

		UMaterialExpressionStaticSwitchParameter* Switch = AddExpression<UMaterialExpressionStaticSwitchParameter>(*Material);
		Switch->ParameterName = TEXT("UseA");
		Switch->DefaultValue = true;
		Switch->A.Connect(0, AddSample(*Material, TexA.Get()));
		Switch->B.Connect(0, AddSample(*Material, TexB.Get()));
		Material->GetEditorOnlyData()->BaseColor.Connect(0, Switch);

		UMaterialExpressionTextureSampleParameter2D* TexParam = AddExpression<UMaterialExpressionTextureSampleParameter2D>(*Material);
		TexParam->ParameterName = TEXT("EmissiveTex");
		TexParam->Texture = TexA.Get();
		TexParam->SamplerType = SAMPLERTYPE_Color;
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, TexParam);

		Material->ForceRecompileForRendering();

		TestTrue(TEXT("Base material static switch true branch references TexA"), Material->GetPartial<FMaterialInterfaceBuildData>().IsTextureReferencedByProperty(MP_BaseColor, TexA.Get()));
		TestFalse(TEXT("Base material static switch ignores dead branch TexB"), Material->GetPartial<FMaterialInterfaceBuildData>().IsTextureReferencedByProperty(MP_BaseColor, TexB.Get()));
		TestTrue(TEXT("Base material texture parameter references default TexA"), Material->GetPartial<FMaterialInterfaceBuildData>().IsTextureReferencedByProperty(MP_EmissiveColor, TexA.Get()));
		TestFalse(TEXT("Base material texture parameter does not reference TexC"), Material->GetPartial<FMaterialInterfaceBuildData>().IsTextureReferencedByProperty(MP_EmissiveColor, TexC.Get()));

		TStrongObjectPtr<UMaterialInstanceConstant> Instance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Material.Get(), false);
		{
			FMaterialParameterMetadata SwitchOverride;
			SwitchOverride.Value = false;
			SwitchOverride.ExpressionGuid = Switch->ExpressionGUID;

			FMaterialParameterMetadata TextureOverride;
			TextureOverride.Value = TexC.Get();

			FMaterialInstanceParameterUpdateContext UpdateContext(Instance.Get());
			UpdateContext.SetParameterValueEditorOnly(FMaterialParameterInfo(TEXT("UseA")), SwitchOverride);
			UpdateContext.SetParameterValueEditorOnly(FMaterialParameterInfo(TEXT("EmissiveTex")), TextureOverride);
		}

		MIR::FModule InstanceModule;
		if (TestTrue(TEXT("Instance module builds once"), BuildModule(*Instance, InstanceModule)))
		{
			TestFalse(TEXT("Instance static switch false branch ignores TexA"), PropertyReferencesTexture(InstanceModule, MP_BaseColor, TexA.Get()));
			TestTrue(TEXT("Instance static switch false branch references TexB"), PropertyReferencesTexture(InstanceModule, MP_BaseColor, TexB.Get()));
			TestFalse(TEXT("Instance texture override no longer references default TexA"), PropertyReferencesTexture(InstanceModule, MP_EmissiveColor, TexA.Get()));
			TestTrue(TEXT("Instance texture override references TexC"), PropertyReferencesTexture(InstanceModule, MP_EmissiveColor, TexC.Get()));
		}

		// Texture-only instance override (shares parent's FMaterialResource with no static permutation of its own).
		TStrongObjectPtr<UMaterialInstanceConstant> TextureOnlyInstance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		TextureOnlyInstance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Material.Get(), false);
		{
			FMaterialParameterMetadata TextureOverride;
			TextureOverride.Value = TexC.Get();
			FMaterialInstanceParameterUpdateContext UpdateContext(TextureOnlyInstance.Get());
			UpdateContext.SetParameterValueEditorOnly(FMaterialParameterInfo(TEXT("EmissiveTex")), TextureOverride);
		}
		TestFalse(TEXT("Texture-only instance no longer references default TexA"), TextureOnlyInstance->GetPartial<FMaterialInterfaceBuildData>().IsTextureReferencedByProperty(MP_EmissiveColor, TexA.Get()));
		TestTrue(TEXT("Texture-only instance references overridden TexC"), TextureOnlyInstance->GetPartial<FMaterialInterfaceBuildData>().IsTextureReferencedByProperty(MP_EmissiveColor, TexC.Get()));
	}

	// 3. VertexInterpolator crossing (Pixel -> Vertex) and TextureProperty (TextureSize without sampling).
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));

		UMaterialExpressionVertexInterpolator* Interpolator = AddExpression<UMaterialExpressionVertexInterpolator>(*Material);
		Interpolator->Input.Connect(0, AddSample(*Material, TexA.Get()));
		Material->GetEditorOnlyData()->BaseColor.Connect(0, Interpolator);

		UMaterialExpressionTextureObject* TexObject = AddExpression<UMaterialExpressionTextureObject>(*Material);
		TexObject->Texture = TexB.Get();
		TexObject->SamplerType = SAMPLERTYPE_Color;
		UMaterialExpressionTextureProperty* TexSize = AddExpression<UMaterialExpressionTextureProperty>(*Material);
		TexSize->Property = TMTM_TextureSize;
		TexSize->TextureObject.Connect(0, TexObject);
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, TexSize);

		Material->ForceRecompileForRendering();

		MIR::FModule Module;
		if (TestTrue(TEXT("Interpolator and TextureProperty module builds once"), BuildModule(*Material, Module)))
		{
			TestTrue(TEXT("BaseColor finds TexA across VertexInterpolator"), PropertyReferencesTexture(Module, MP_BaseColor, TexA.Get()));

			bool bSawTexAInVertexStage = false;
			MaterialTranslation::WalkMaterialProperty(Module, MP_BaseColor, [&](const MIR::FValue* Value, MIR::EStage Stage)
			{
				if (MaterialTranslation::GetReferencedTextureObject(Module, Value) == TexA.Get() && Stage == MIR::Stage_Vertex)
				{
					bSawTexAInVertexStage = true;
					return false;
				}
				return true;
			});
			TestTrue(TEXT("VertexInterpolator walk visits TexA in Stage_Vertex"), bSawTexAInVertexStage);

			TestTrue(TEXT("EmissiveColor finds TexB through TextureProperty TextureSize"), PropertyReferencesTexture(Module, MP_EmissiveColor, TexB.Get()));
			TestFalse(TEXT("EmissiveColor does not reference TexA"), PropertyReferencesTexture(Module, MP_EmissiveColor, TexA.Get()));
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialModuleAnalysisAutomationTest, "System.Engine.Materials.ModuleWalker.AnalyzeMaterial", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialModuleAnalysisAutomationTest::RunTest(const FString& Parameters)
{
	using namespace MaterialModuleWalkerTests;

	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: this process cannot render."));
		return true;
	}

	const TStrongObjectPtr<UTexture2D> TexA = NewTestTexture();

	// 1. Core FMaterialAnalysisResult fields + custom output (ClearCoatBottomNormal).
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->SetShadingModel(MSM_ClearCoat);

		UMaterialExpressionTextureCoordinate* Uv3 = AddExpression<UMaterialExpressionTextureCoordinate>(*Material);
		Uv3->CoordinateIndex = 3;
		UMaterialExpressionTextureSample* Sample = AddSample(*Material, TexA.Get());
		Sample->Coordinates.Connect(0, Uv3);
		Material->GetEditorOnlyData()->BaseColor.Connect(0, Sample);

		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, AddExpression<UMaterialExpressionVertexColor>(*Material));
		Material->GetEditorOnlyData()->Normal.Connect(0, AddExpression<UMaterialExpressionWorldPosition>(*Material));
		Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, AddExpression<UMaterialExpressionPixelNormalWS>(*Material));

		UMaterialExpressionConstant* ConstZero = AddExpression<UMaterialExpressionConstant>(*Material);
		ConstZero->R = 0.0f;
		Material->GetEditorOnlyData()->Metallic.Connect(0, ConstZero);

		UMaterialExpressionVertexInterpolator* ViSample = AddExpression<UMaterialExpressionVertexInterpolator>(*Material);
		ViSample->Input.Connect(0, AddSample(*Material, TexA.Get()));
		Material->GetEditorOnlyData()->Specular.Connect(0, ViSample);

		UMaterialExpressionTextureCoordinate* Uv1 = AddExpression<UMaterialExpressionTextureCoordinate>(*Material);
		Uv1->CoordinateIndex = 1;
		UMaterialExpressionClearCoatNormalCustomOutput* ClearCoatOut = AddExpression<UMaterialExpressionClearCoatNormalCustomOutput>(*Material);
		ClearCoatOut->Input.Connect(0, Uv1);

		Material->ForceRecompileForRendering();

		MIR::FModule Module;
		if (TestTrue(TEXT("Analysis test material builds once"), BuildModule(*Material, Module)))
		{
			FMaterialAnalysisResult Result;

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, Result);
			TestTrue(TEXT("BaseColor records UV3"), Result.TextureCoordinates.Num() == 4 && Result.TextureCoordinates[3] && !Result.TextureCoordinates[0]);
			TestFalse(TEXT("BaseColor does not require vertex data"), Result.bRequiresVertexData);
			TestEqual(TEXT("BaseColor estimates 1 PS texture sample"), (int32)Result.EstimatedNumTextureSamplesPS, 1);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_EmissiveColor, Result);
			TestTrue(TEXT("VertexColor requires vertex data"), Result.bRequiresVertexData);
			TestFalse(TEXT("VertexColor does not require world position"), Result.bRequiresWorldPosition);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Normal, Result);
			TestTrue(TEXT("WorldPosition requires vertex data"), Result.bRequiresVertexData);
			TestTrue(TEXT("WorldPosition requires world position"), Result.bRequiresWorldPosition);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_AmbientOcclusion, Result);
			TestTrue(TEXT("PixelNormalWS requires vertex data"), Result.bRequiresVertexData);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Metallic, Result);
			TestFalse(TEXT("Constant does not require vertex data"), Result.bRequiresVertexData);
			TestEqual(TEXT("Constant uses 0 texcoords"), Result.TextureCoordinates.Num(), 0);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Specular, Result);
			TestEqual(TEXT("VertexInterpolator texture sample counted in VS"), (int32)Result.EstimatedNumTextureSamplesVS, 1);
			TestEqual(TEXT("VertexInterpolator texture sample not counted in PS"), (int32)Result.EstimatedNumTextureSamplesPS, 0);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Roughness, Result);
			TestEqual(TEXT("Unconnected property yields empty analysis"), Result.TextureCoordinates.Num(), 0);

			// Custom output lookup works with both bare group name and GetFunctionName() ("GetClearCoatBottomNormal").
			MaterialTranslation::AnalyzeMaterialCustomOutput(Module, TEXTVIEW("ClearCoatBottomNormal"), 0, Result);
			TestTrue(TEXT("Custom output bare name records UV1"), Result.TextureCoordinates.Num() == 2 && Result.TextureCoordinates[1]);

			MaterialTranslation::AnalyzeMaterialCustomOutput(Module, ClearCoatOut->GetFunctionName(), 0, Result);
			TestTrue(TEXT("Custom output GetFunctionName records UV1"), Result.TextureCoordinates.Num() == 2 && Result.TextureCoordinates[1]);

			FMaterialAnalysisResult ViaInterface;
			Material->GetPartial<FMaterialInterfaceBuildData>().AnalyzeMaterialCustomOutput(ClearCoatOut, 0, ViaInterface);
			TestTrue(TEXT("UMaterialInterface::AnalyzeMaterialCustomOutput records UV1"), ViaInterface.TextureCoordinates.Num() == 2 && ViaInterface.TextureCoordinates[1]);
		}
	}

	// 2. ShadingModel expression analysis (including static switch override on MIC).
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		if (FByteProperty* ShadingModelProp = FindFProperty<FByteProperty>(UMaterial::StaticClass(), TEXT("ShadingModel")))
		{
			ShadingModelProp->SetPropertyValue_InContainer(Material.Get(), static_cast<uint8>(MSM_FromMaterialExpression));
		}

		UMaterialExpressionShadingModel* DefaultLit = AddExpression<UMaterialExpressionShadingModel>(*Material);
		DefaultLit->ShadingModel = MSM_DefaultLit;
		UMaterialExpressionShadingModel* Subsurface = AddExpression<UMaterialExpressionShadingModel>(*Material);
		Subsurface->ShadingModel = MSM_Subsurface;

		UMaterialExpressionStaticSwitchParameter* Switch = AddExpression<UMaterialExpressionStaticSwitchParameter>(*Material);
		Switch->ParameterName = TEXT("UseSubsurface");
		Switch->DefaultValue = false;
		Switch->A.Connect(0, Subsurface);
		Switch->B.Connect(0, DefaultLit);
		Material->GetEditorOnlyData()->ShadingModelFromMaterialExpression.Connect(0, Switch);
		Material->ForceRecompileForRendering();

		FMaterialAnalysisResult BaseResult;
		Material->GetPartial<FMaterialInterfaceBuildData>().AnalyzeMaterialPropertyEx(MP_ShadingModel, BaseResult);
		TestTrue(TEXT("Base material shading model includes DefaultLit"), BaseResult.ShadingModels.HasShadingModel(MSM_DefaultLit));
		TestFalse(TEXT("Base material shading model excludes Subsurface"), BaseResult.ShadingModels.HasShadingModel(MSM_Subsurface));

		TStrongObjectPtr<UMaterialInstanceConstant> Instance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Material.Get(), false);
		{
			FMaterialParameterMetadata Override;
			Override.Value = true;
			Override.ExpressionGuid = Switch->ExpressionGUID;
			FMaterialInstanceParameterUpdateContext UpdateContext(Instance.Get());
			UpdateContext.SetParameterValueEditorOnly(FMaterialParameterInfo(TEXT("UseSubsurface")), Override);
		}
		FMaterialAnalysisResult InstanceResult;
		Instance->GetPartial<FMaterialInterfaceBuildData>().AnalyzeMaterialPropertyEx(MP_ShadingModel, InstanceResult);
		TestTrue(TEXT("MIC shading model includes Subsurface"), InstanceResult.ShadingModels.HasShadingModel(MSM_Subsurface));
		TestFalse(TEXT("MIC shading model excludes DefaultLit"), InstanceResult.ShadingModels.HasShadingModel(MSM_DefaultLit));
	}

	// 3. Primitive data detection (MeshMerge + glTF parity).
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));

		UMaterialExpressionBounds* ObjBounds = AddExpression<UMaterialExpressionBounds>(*Material);
		ObjBounds->Type = MEILB_ObjectLocal;
		Material->GetEditorOnlyData()->BaseColor.Connect(0, ObjBounds);

		UMaterialExpressionCustom* CustomBounds = AddExpression<UMaterialExpressionCustom>(*Material);
		CustomBounds->OutputType = CMOT_Float3;
		CustomBounds->Code = TEXT("return GetPrimitiveData(Parameters).LocalObjectBoundsMax;");
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, CustomBounds);

		Material->GetEditorOnlyData()->Normal.Connect(0, AddExpression<UMaterialExpressionObjectPositionWS>(*Material));
		Material->GetEditorOnlyData()->Specular.Connect(0, AddExpression<UMaterialExpressionObjectOrientation>(*Material));
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddExpression<UMaterialExpressionObjectRadius>(*Material));
		Material->GetEditorOnlyData()->Metallic.Connect(0, AddExpression<UMaterialExpressionObjectBounds>(*Material));

		UMaterialExpressionScalarParameter* Cpd = AddExpression<UMaterialExpressionScalarParameter>(*Material);
		Cpd->ParameterName = TEXT("CustomPrimParam");
		Cpd->bUseCustomPrimitiveData = true;
		Cpd->PrimitiveDataIndex = 0;
		Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, Cpd);

		Material->ForceRecompileForRendering();

		MIR::FModule Module;
		if (TestTrue(TEXT("Primitive data material builds once"), BuildModule(*Material, Module)))
		{
			FMaterialAnalysisResult Result;
			MaterialTranslation::FMaterialPrimitiveDataUsage PrimData;

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, Result, &PrimData);
			TestTrue(TEXT("ObjectLocalBounds sets bUsesLocalBounds"), PrimData.bUsesLocalBounds);
			TestFalse(TEXT("ObjectLocalBounds does not set bUsesWorldSpaceData"), PrimData.bUsesWorldSpaceData);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_EmissiveColor, Result, &PrimData);
			TestTrue(TEXT("Custom HLSL LocalObjectBounds sets bUsesLocalBounds"), PrimData.bUsesLocalBounds);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Normal, Result, &PrimData);
			TestTrue(TEXT("ObjectPositionWS sets bUsesWorldSpaceData"), PrimData.bUsesWorldSpaceData);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Specular, Result, &PrimData);
			TestTrue(TEXT("ObjectOrientation sets bUsesWorldSpaceData"), PrimData.bUsesWorldSpaceData);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Roughness, Result, &PrimData);
			TestTrue(TEXT("ObjectRadius sets bUsesWorldSpaceData"), PrimData.bUsesWorldSpaceData);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Metallic, Result, &PrimData);
			TestTrue(TEXT("ObjectBounds sets bUsesWorldSpaceData"), PrimData.bUsesWorldSpaceData);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_AmbientOcclusion, Result, &PrimData);
			TestTrue(TEXT("CustomPrimitiveData sets bUsesCustomPrimitiveData"), PrimData.bUsesCustomPrimitiveData);
		}
	}

	// 4. Runtime pass/quality switch pruning (bDefaultRuntimeSwitchBranchesOnly for glTF).
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		UMaterialExpressionConstant3Vector* SafeColor = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
		SafeColor->Constant = FLinearColor(0.5f, 0.5f, 0.5f, 1.0f);
		UMaterialExpressionVertexColor* VertexColor = AddExpression<UMaterialExpressionVertexColor>(*Material);

		UMaterialExpressionGIReplace* GiReplace = AddExpression<UMaterialExpressionGIReplace>(*Material);
		GiReplace->Default.Connect(0, SafeColor);
		GiReplace->DynamicIndirect.Connect(0, VertexColor);
		Material->GetEditorOnlyData()->BaseColor.Connect(0, GiReplace);

		UMaterialExpressionShadowReplace* ShadowReplace = AddExpression<UMaterialExpressionShadowReplace>(*Material);
		ShadowReplace->Default.Connect(0, SafeColor);
		ShadowReplace->Shadow.Connect(0, VertexColor);
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, ShadowReplace);

		UMaterialExpressionReflectionCapturePassSwitch* ReflSwitch = AddExpression<UMaterialExpressionReflectionCapturePassSwitch>(*Material);
		ReflSwitch->Default.Connect(0, SafeColor);
		ReflSwitch->Reflection.Connect(0, VertexColor);
		Material->GetEditorOnlyData()->Normal.Connect(0, ReflSwitch);

		UMaterialExpressionRayTracingQualitySwitch* RtSwitch = AddExpression<UMaterialExpressionRayTracingQualitySwitch>(*Material);
		RtSwitch->Normal.Connect(0, SafeColor);
		RtSwitch->RayTraced.Connect(0, VertexColor);
		Material->GetEditorOnlyData()->Specular.Connect(0, RtSwitch);

		Material->ForceRecompileForRendering();

		MIR::FModule Module;
		if (TestTrue(TEXT("Runtime switch material builds once"), BuildModule(*Material, Module)))
		{
			const MaterialTranslation::FMaterialAnalysisOptions AllBranches{ .bDefaultRuntimeSwitchBranchesOnly = false };
			const MaterialTranslation::FMaterialAnalysisOptions DefaultOnly{ .bDefaultRuntimeSwitchBranchesOnly = true };
			FMaterialAnalysisResult Result;

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, Result, nullptr, AllBranches);
			TestTrue(TEXT("GIReplace all-branches sees VertexColor"), Result.bRequiresVertexData);
			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, Result, nullptr, DefaultOnly);
			TestFalse(TEXT("GIReplace default-only ignores DynamicIndirect VertexColor"), Result.bRequiresVertexData);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_EmissiveColor, Result, nullptr, AllBranches);
			TestTrue(TEXT("ShadowReplace all-branches sees VertexColor"), Result.bRequiresVertexData);
			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_EmissiveColor, Result, nullptr, DefaultOnly);
			TestFalse(TEXT("ShadowReplace default-only ignores Shadow VertexColor"), Result.bRequiresVertexData);

			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Normal, Result, nullptr, AllBranches);
			TestTrue(TEXT("ReflectionCapturePassSwitch all-branches sees VertexColor"), Result.bRequiresVertexData);
			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Normal, Result, nullptr, DefaultOnly);
			TestFalse(TEXT("ReflectionCapturePassSwitch default-only ignores Reflection VertexColor"), Result.bRequiresVertexData);

			if (FDataDrivenShaderPlatformInfo::GetSupportsRayTracing(GMaxRHIShaderPlatform))
			{
				MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Specular, Result, nullptr, AllBranches);
				TestTrue(TEXT("RayTracingQualitySwitch all-branches sees VertexColor"), Result.bRequiresVertexData);
			}
			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_Specular, Result, nullptr, DefaultOnly);
			TestFalse(TEXT("RayTracingQualitySwitch default-only ignores RayTraced VertexColor"), Result.bRequiresVertexData);
		}
	}

	// 5. VertexColor through VertexInterpolator and instance-delegated MaterialInterface overrides.
	{
		TStrongObjectPtr<UTexture2D> DefaultTex = NewTestTexture();
		TStrongObjectPtr<UTexture2D> OverrideTex = NewTestTexture();

		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		UMaterialExpressionVertexColor* VertexColor = AddExpression<UMaterialExpressionVertexColor>(*Material);
		UMaterialExpressionVertexInterpolator* Interp = AddExpression<UMaterialExpressionVertexInterpolator>(*Material);
		Interp->Input.Connect(0, VertexColor);
		Material->GetEditorOnlyData()->BaseColor.Connect(0, Interp);

		UMaterialExpressionTextureSampleParameter2D* TexParam = AddExpression<UMaterialExpressionTextureSampleParameter2D>(*Material);
		TexParam->ParameterName = FName(TEXT("EmissiveTex"));
		TexParam->Texture = DefaultTex.Get();
		TexParam->SamplerType = SAMPLERTYPE_Color;
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, TexParam);
		Material->ForceRecompileForRendering();

		TStrongObjectPtr<UMaterialInstanceConstant> Instance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Material.Get(), false);
		{
			FMaterialParameterMetadata TextureOverride;
			TextureOverride.Value = OverrideTex.Get();
			FMaterialInstanceParameterUpdateContext UpdateContext(Instance.Get());
			UpdateContext.SetParameterValueEditorOnly(FMaterialParameterInfo(TEXT("EmissiveTex")), TextureOverride);
		}

		MIR::FModule Module;
		if (TestTrue(TEXT("Texture-only MaterialInstance builds via BuildMaterialToMIR"), MaterialTranslation::BuildMaterialModule(*Instance, GMaxRHIShaderPlatform, Module, /*bForceRecompileIfMissing=*/true)))
		{
			FMaterialAnalysisResult InterpResult;
			MaterialTranslation::AnalyzeMaterialProperty(Module, MP_BaseColor, InterpResult);
			TestTrue(TEXT("VertexColor through VertexInterpolator sets bRequiresVertexData"), InterpResult.bRequiresVertexData);

			// Omit explicit MaterialInterface to verify BuildMaterialToMIR bound ModuleData.MaterialInterface to the instance (not its parent).
			TestTrue(TEXT("Instance override texture found without explicit MaterialInterface"), MaterialTranslation::IsTextureReferencedByProperty(Module, MP_EmissiveColor, OverrideTex.Get()));
			TestFalse(TEXT("Replaced default texture not reported on instance"), MaterialTranslation::IsTextureReferencedByProperty(Module, MP_EmissiveColor, DefaultTex.Get()));
		}
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
