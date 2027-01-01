// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Font.h"
#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "MaterialCompiler.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialExpressionActorPositionWS.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAtmosphericFogColor.h"
#include "Materials/MaterialExpressionBounds.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionChannelMaskParameter.h"
#include "Materials/MaterialExpressionCloudLayer.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionCollectionTransform.h"
#include "Materials/MaterialExpressionColorRamp.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConvert.h"
#include "Materials/MaterialExpressionCurveAtlasRowParameter.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionDBufferTexture.h"
#include "Materials/MaterialExpressionDecalColor.h"
#include "Materials/MaterialExpressionDecalDerivative.h"
#include "Materials/MaterialExpressionDecalLifetimeOpacity.h"
#include "Materials/MaterialExpressionDecalMipmapLevel.h"
#include "Materials/MaterialExpressionDepthFade.h"
#include "Materials/MaterialExpressionDepthOfFieldFunction.h"
#include "Materials/MaterialExpressionDeterminantSign.h"
#include "Materials/MaterialExpressionDistanceCullFade.h"
#include "Materials/MaterialExpressionDistanceFieldApproxAO.h"
#include "Materials/MaterialExpressionDistanceFieldGradient.h"
#include "Materials/MaterialExpressionDistanceFieldsRenderingSwitch.h"
#include "Materials/MaterialExpressionDistanceToNearestSurface.h"
#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionDynamicParameter.h"
#include "Materials/MaterialExpressionEyeAdaptation.h"
#include "Materials/MaterialExpressionEyeAdaptationInverse.h"
#include "Materials/MaterialExpressionFontSample.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionHairAttributes.h"
#include "Materials/MaterialExpressionHairColor.h"
#include "Materials/MaterialExpressionLightVector.h"
#include "Materials/MaterialExpressionLightmapUVs.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionMainDirectionalLight.h"
#include "Materials/MaterialExpressionMapARPassthroughCameraUV.h"
#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionMeshPaintTextureReplace.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionNeuralPostProcessNode.h"
#include "Materials/MaterialExpressionNoise.h"
#include "Materials/MaterialExpressionObjectBounds.h"
#include "Materials/MaterialExpressionObjectLocalBounds.h"
#include "Materials/MaterialExpressionObjectOrientation.h"
#include "Materials/MaterialExpressionObjectPositionWS.h"
#include "Materials/MaterialExpressionObjectRadius.h"
#include "Materials/MaterialExpressionOutlineLerp.h"
#include "Materials/MaterialExpressionParticleColor.h"
#include "Materials/MaterialExpressionParticleDirection.h"
#include "Materials/MaterialExpressionParticleMotionBlurFade.h"
#include "Materials/MaterialExpressionParticlePositionWS.h"
#include "Materials/MaterialExpressionParticleRadius.h"
#include "Materials/MaterialExpressionParticleRandom.h"
#include "Materials/MaterialExpressionParticleRelativeTime.h"
#include "Materials/MaterialExpressionParticleSize.h"
#include "Materials/MaterialExpressionParticleSpeed.h"
#include "Materials/MaterialExpressionParticleSpriteRotation.h"
#include "Materials/MaterialExpressionParticleSubUVProperties.h"
#include "Materials/MaterialExpressionPathTracingBufferTexture.h"
#include "Materials/MaterialExpressionPerInstanceCustomData.h"
#include "Materials/MaterialExpressionPerInstanceFadeAmount.h"
#include "Materials/MaterialExpressionPerInstanceRandom.h"
#include "Materials/MaterialExpressionPixelDepth.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionPostVolumeUserFlagTest.h"
#include "Materials/MaterialExpressionPreSkinnedLocalBounds.h"
#include "Materials/MaterialExpressionPreSkinnedNormal.h"
#include "Materials/MaterialExpressionPreSkinnedPosition.h"
#include "Materials/MaterialExpressionPrecomputedAOMask.h"
#include "Materials/MaterialExpressionPrimitiveData.h"
#include "Materials/MaterialExpressionRecordTextureStreamingInfo.h"
#include "Materials/MaterialExpressionReflectionVectorWS.h"
#include "Materials/MaterialExpressionSceneColor.h"
#include "Materials/MaterialExpressionSceneDepth.h"
#include "Materials/MaterialExpressionSceneDepthWithoutWater.h"
#include "Materials/MaterialExpressionSceneTexelSize.h"
#include "Materials/MaterialExpressionSceneTexture.h"
#include "Materials/MaterialExpressionScreenPosition.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightDirection.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightIlluminance.h"
#include "Materials/MaterialExpressionSkyAtmosphereViewLuminance.h"
#include "Materials/MaterialExpressionSkyLightEnvMapSample.h"
#include "Materials/MaterialExpressionSobol.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionSpeedTree.h"
#include "Materials/MaterialExpressionSphericalParticleOpacity.h"
#include "Materials/MaterialExpressionTemporalSobol.h"
#include "Materials/MaterialExpressionTextureProperty.h"
#include "Materials/MaterialExpressionTextureSampleParameter2DArray.h"
#include "Materials/MaterialExpressionTextureSampleParameterCubeArray.h"
#include "Materials/MaterialExpressionTwoSidedSign.h"
#include "Materials/MaterialExpressionUserSceneTexture.h"
#include "Materials/MaterialExpressionVectorNoise.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionVertexTangentWS.h"
#include "Materials/MaterialExpressionViewProperty.h"
#include "Materials/MaterialExpressionViewSize.h"
#include "Materials/MaterialExpressionVolumetricAdvancedMaterialInput.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "MaterialShared.h"
#include "Misc/ScopeExit.h"
#include "RenderUtils.h"
#include "StaticParameterSet.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace MaterialTranslationLegacyBatch3Tests
{
	template<typename ExpressionType>
	static ExpressionType* AddExpression(UMaterial& Material)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&Material);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Material = &Material;
		return Expression;
	}

	static bool Reports(const TArray<FString>& Errors, const TCHAR* Message)
	{
		return Errors.ContainsByPredicate([Message](const FString& Error) { return Error.Contains(Message); });
	}

	// The component of a vector expression, as a scalar.
	static UMaterialExpressionComponentMask* AddComponent(UMaterial& Material, UMaterialExpression* Input, int32 Component, int32 OutputIndex = 0)
	{
		UMaterialExpressionComponentMask* Mask = AddExpression<UMaterialExpressionComponentMask>(Material);
		Mask->R = Component == 0;
		Mask->G = Component == 1;
		Mask->B = Component == 2;
		Mask->A = Component == 3;
		Mask->Input.Connect(OutputIndex, Input);
		return Mask;
	}

	static UMaterialExpression* AddSum(UMaterial& Material, const TArray<UMaterialExpression*>& Terms)
	{
		UMaterialExpression* Sum = Terms[0];
		for (int32 Index = 1; Index < Terms.Num(); ++Index)
		{
			UMaterialExpressionAdd* Add = AddExpression<UMaterialExpressionAdd>(Material);
			Add->A.Connect(0, Sum);
			Add->B.Connect(0, Terms[Index]);
			Sum = Add;
		}
		return Sum;
	}

	static TStrongObjectPtr<UMaterial> NewLegacyMaterial()
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Legacy;
		return Material;
	}

	// Shows a preview of an expression as the emissive color, like the node previews of the material editor.
	struct FPreviewMaterialResource : public FMaterialResource
	{
		UMaterialExpression* PreviewExpression = nullptr;

		virtual int32 CompilePropertyAndSetMaterialProperty(EMaterialProperty Property, FMaterialCompiler* Compiler, EShaderFrequency OverrideShaderFrequency, bool bUsePreviousFrameTime) const override
		{
			if (!PreviewExpression || Property != MP_EmissiveColor)
			{
				return FMaterialResource::CompilePropertyAndSetMaterialProperty(Property, Compiler, OverrideShaderFrequency, bUsePreviousFrameTime);
			}
			Compiler->SetMaterialProperty(Property, OverrideShaderFrequency, bUsePreviousFrameTime);
			return Compiler->ForceCast(PreviewExpression->CompilePreview(Compiler, 0), MCT_Float3);
		}
	};

	// Translates the material with the legacy translator, which runs the Compile of each expression through FHLSLMaterialTranslator,
	// and returns the generated Material.ush, or an empty string when the translation fails. The compile errors go to OutErrors, or
	// to the test when OutErrors is null. A successful translation's output, such as its uniform expressions, goes to OutCompilationOutput.
	// With a PreviewExpression, the emissive color is the CompilePreview of that expression.
	static FString TranslateLegacy(FAutomationTestBase& Test, UMaterial& Material, TArray<FString>* OutErrors = nullptr, FMaterialCompilationOutput* OutCompilationOutput = nullptr,
		UMaterialExpression* PreviewExpression = nullptr)
	{
		Material.UpdateCachedExpressionData();

		FPreviewMaterialResource Resource;
		Resource.PreviewExpression = PreviewExpression;
		Resource.SetMaterial(&Material, nullptr, GMaxRHIShaderPlatform, EMaterialQualityLevel::High);
		FMaterialShaderMapId ShaderMapId;
		Resource.BuildShaderMapId(ShaderMapId, nullptr);
		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);

		TArray<FString> CompileErrors;
		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = GetMaxSupportedFeatureLevel(Resource.GetShaderPlatform());
		Params.QualityLevel = Resource.GetQualityLevel();
		Params.StaticParameters = &StaticParameters;
		Params.ShaderMapId = &ShaderMapId;
		Params.OutCompileErrors = &CompileErrors;
		Params.bForceDisableTranslationDDC = true;

		FMaterialCompilationOutput CompilationOutput;
		TRefCountPtr<FSharedShaderCompilerEnvironment> Environment;
		const bool bTranslated = MaterialTranslation::TranslateMaterialToHLSL(Params, CompilationOutput, Environment) == MaterialTranslation::EMaterialTranslationResult::Succeeded;
		for (const FString& Error : Resource.GetCompileErrors())
		{
			CompileErrors.AddUnique(Error);
		}
		if (OutErrors)
		{
			*OutErrors = CompileErrors;
		}
		else
		{
			for (const FString& Error : CompileErrors)
			{
				Test.AddError(Error);
			}
		}
		if (ShaderMapId.bUsingNewHLSLGenerator)
		{
			Test.AddError(TEXT("The legacy translation of the test material ran the new translator."));
			return FString();
		}
		if (!bTranslated)
		{
			if (!OutErrors)
			{
				Test.AddError(TEXT("The legacy translation of the test material failed."));
			}
			return FString();
		}
		if (OutCompilationOutput)
		{
			*OutCompilationOutput = CompilationOutput;
		}

		const FString* Source = Environment->IncludeVirtualPathToContentsMap.Find(TEXT("/Engine/Generated/Material.ush"));
		return Source ? *Source : FString();
	}
}

// The legacy translator runs the Compile of the position and camera expressions, which moved to translation partials. An expression
// left out of the translation, or compiled to another HLSL function, drops its code from the source. The generated source also holds
// the whole material template, so each check looks for the assignment an expression emits into the material body.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch3Test,
	"System.Engine.Materials.Translation.Legacy.Batch3Expressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch3Test::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();

	UMaterialExpressionPixelNormalWS* Normal = AddExpression<UMaterialExpressionPixelNormalWS>(*Material);

	TArray<UMaterialExpression*> Terms;

	Terms.Add(AddComponent(*Material, AddExpression<UMaterialExpressionCameraPositionWS>(*Material), 0));

	UMaterialExpressionWorldPosition* AbsoluteWorld = AddExpression<UMaterialExpressionWorldPosition>(*Material);
	AbsoluteWorld->WorldPositionShaderOffset = WPT_Default;
	Terms.Add(AddComponent(*Material, AbsoluteWorld, 1, 0));
	UMaterialExpressionWorldPosition* RelativeWorld = AddExpression<UMaterialExpressionWorldPosition>(*Material);
	RelativeWorld->WorldPositionShaderOffset = WPT_CameraRelativeNoOffsets;
	Terms.Add(AddComponent(*Material, RelativeWorld, 2, 0));

	UMaterialExpressionLocalPosition* LocalPosition = AddExpression<UMaterialExpressionLocalPosition>(*Material);
	LocalPosition->IncludedOffsets = EPositionIncludedOffsets::ExcludeOffsets;
	LocalPosition->LocalOrigin = ELocalPositionOrigin::Primitive;
	Terms.Add(AddComponent(*Material, LocalPosition, 0));

	UMaterialExpressionActorPositionWS* ActorPosition = AddExpression<UMaterialExpressionActorPositionWS>(*Material);
	ActorPosition->OriginType = EPositionOrigin::CameraRelative;
	Terms.Add(AddComponent(*Material, ActorPosition, 1));

	UMaterialExpressionObjectPositionWS* ObjectPosition = AddExpression<UMaterialExpressionObjectPositionWS>(*Material);
	ObjectPosition->OriginType = EPositionOrigin::Absolute;
	Terms.Add(AddComponent(*Material, ObjectPosition, 2));

	UMaterialExpressionScreenPosition* ScreenPosition = AddExpression<UMaterialExpressionScreenPosition>(*Material);
	Terms.Add(AddComponent(*Material, ScreenPosition, 0, 0));
	Terms.Add(AddComponent(*Material, ScreenPosition, 1, 1));

	Terms.Add(AddExpression<UMaterialExpressionPixelDepth>(*Material));

	Terms.Add(AddComponent(*Material, AddExpression<UMaterialExpressionReflectionVectorWS>(*Material), 0));
	UMaterialExpressionReflectionVectorWS* CustomReflection = AddExpression<UMaterialExpressionReflectionVectorWS>(*Material);
	CustomReflection->CustomWorldNormal.Connect(0, Normal);
	CustomReflection->bNormalizeCustomWorldNormal = true;
	Terms.Add(AddComponent(*Material, CustomReflection, 1));

	Terms.Add(AddExpression<UMaterialExpressionTwoSidedSign>(*Material));
	Terms.Add(AddExpression<UMaterialExpressionDeterminantSign>(*Material));

	Material->GetEditorOnlyData()->Roughness.Connect(0, AddSum(*Material, Terms));

	struct FExpectation
	{
		const TCHAR* Description;
		const TCHAR* Fragment;
	};
	// The fragments name the function each expression calls and leave out the code around the call, which depends on whether analytic
	// derivatives and the other translation options are on.
	const FExpectation Expectations[] =
	{
		{ TEXT("CameraPositionWS reads the world camera origin"), TEXT("= GetWorldCameraOrigin(Parameters);") },
		{ TEXT("WorldPosition with default offsets reads the absolute world position"), TEXT("GetWorldPosition(Parameters)") },
		{ TEXT("WorldPosition camera relative without offsets reads the translated position"), TEXT("GetTranslatedWorldPosition_NoMaterialOffsets(Parameters)") },
		{ TEXT("LocalPosition of the primitive without offsets"), TEXT("GetPositionPrimitiveSpace_NoMaterialOffsets(Parameters)") },
		{ TEXT("ActorPositionWS camera relative reads the translated actor position"), TEXT("GetActorTranslatedWorldPosition(Parameters).g") },
		{ TEXT("ObjectPositionWS absolute reads the object world position"), TEXT("GetObjectWorldPosition(Parameters)") },
		{ TEXT("ScreenPosition output 0 is the viewport UV"), TEXT("= GetViewportUV(Parameters);") },
		{ TEXT("ScreenPosition output 1 is the pixel position"), TEXT("= GetPixelPosition(Parameters);") },
		{ TEXT("PixelDepth reads the pixel depth"), TEXT("GetPixelDepth(Parameters)") },
		{ TEXT("ReflectionVectorWS without a normal reads the reflection vector"), TEXT("Parameters.ReflectionVector.r") },
		{ TEXT("ReflectionVectorWS with a normal reflects about it and passes the normalize flag"), TEXT("= ReflectionAboutCustomWorldNormal(Parameters, Parameters.WorldNormal, true);") },
		{ TEXT("TwoSidedSign reads the two sided sign"), TEXT("Parameters.TwoSidedSign);") },
		{ TEXT("DeterminantSign reads the sign of the primitive flags"), TEXT("= GetPrimitive_DeterminantSign_FromFlags(GetPrimitiveData(Parameters).Flags);") },
	};

	// The material template contains some of the fragments itself, so a fragment counts only when the material with the expressions has
	// more of it than a material without any of them.
	const auto CountOf = [](const FString& Source, const TCHAR* Fragment)
	{
		int32 Count = 0;
		for (int32 Position = Source.Find(Fragment, ESearchCase::CaseSensitive); Position != INDEX_NONE; Position = Source.Find(Fragment, ESearchCase::CaseSensitive, ESearchDir::FromStart, Position + 1))
		{
			++Count;
		}
		return Count;
	};

	// The code around the calls changes with the analytic derivative and the LWC settings, so the calls are checked with each on and off.
	IConsoleVariable* AnalyticDeriv = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MaterialEditor.AnalyticDeriv"));
	IConsoleVariable* LWCEnabled = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MaterialEditor.LWCEnabled"));
	UTEST_NOT_NULL(TEXT("The analytic derivative console variable exists"), AnalyticDeriv);
	UTEST_NOT_NULL(TEXT("The LWC console variable exists"), LWCEnabled);
	const int32 PreviousAnalyticDeriv = AnalyticDeriv->GetInt();
	const int32 PreviousLWCEnabled = LWCEnabled->GetInt();
	ON_SCOPE_EXIT
	{
		AnalyticDeriv->Set(PreviousAnalyticDeriv, ECVF_SetByCode);
		LWCEnabled->Set(PreviousLWCEnabled, ECVF_SetByCode);
	};

	// The translated source of a material whose roughness is the given expression output, or of the empty material.
	const auto TranslateOutput = [this](UMaterialExpression* (*MakeExpression)(UMaterial&), int32 OutputIndex)
	{
		const TStrongObjectPtr<UMaterial> OutputMaterial = NewLegacyMaterial();
		if (MakeExpression)
		{
			OutputMaterial->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*OutputMaterial, MakeExpression(*OutputMaterial), 0, OutputIndex));
		}
		return TranslateLegacy(*this, *OutputMaterial);
	};

	for (const int32 LWCValue : { 1, 0 })
	{
		for (const int32 AnalyticDerivValue : { 1, 0 })
		{
			LWCEnabled->Set(LWCValue, ECVF_SetByCode);
			AnalyticDeriv->Set(AnalyticDerivValue, ECVF_SetByCode);
			// A console variable set from a higher priority source ignores the Set, which would run the same mode twice.
			UTEST_EQUAL(TEXT("The analytic derivative setting took effect"), AnalyticDeriv->GetInt(), AnalyticDerivValue);
			UTEST_EQUAL(TEXT("The LWC setting took effect"), LWCEnabled->GetInt(), LWCValue);
			const FString Setting = FString::Printf(TEXT("LWC %d, analytic derivatives %d"), LWCValue, AnalyticDerivValue);

			// The material template contains some of the fragments itself, so a fragment counts only when the material with the expressions has
			// more of it than a material without any of them.
			const FString EmptySource = TranslateOutput(nullptr, 0);
			UTEST_FALSE(*FString::Printf(TEXT("The legacy translation of the empty material produced source (%s)"), *Setting), EmptySource.IsEmpty());

			const FString Source = TranslateLegacy(*this, *Material);
			UTEST_FALSE(*FString::Printf(TEXT("The legacy translation produced source (%s)"), *Setting), Source.IsEmpty());
			for (const FExpectation& Expectation : Expectations)
			{
				UTEST_TRUE(*FString::Printf(TEXT("%s (%s)"), Expectation.Description, *Setting), CountOf(Source, Expectation.Fragment) > CountOf(EmptySource, Expectation.Fragment));
			}

			// The camera relative actor position does not read the absolute actor position.
			UTEST_FALSE(*FString::Printf(TEXT("ActorPositionWS camera relative does not read the absolute actor position (%s)"), *Setting), Source.Contains(TEXT("= GetActorWorldPosition(Parameters)"), ESearchCase::CaseSensitive));

			// Each output of ScreenPosition reads its own value.
			for (const int32 OutputIndex : { 0, 1 })
			{
				const FString ScreenSource = TranslateOutput([](UMaterial& Owner) -> UMaterialExpression* { return AddExpression<UMaterialExpressionScreenPosition>(Owner); }, OutputIndex);
				const bool bReadsViewportUV = CountOf(ScreenSource, TEXT("= GetViewportUV(Parameters);")) > CountOf(EmptySource, TEXT("= GetViewportUV(Parameters);"));
				const bool bReadsPixelPosition = CountOf(ScreenSource, TEXT("= GetPixelPosition(Parameters);")) > CountOf(EmptySource, TEXT("= GetPixelPosition(Parameters);"));
				UTEST_EQUAL(*FString::Printf(TEXT("ScreenPosition output reads the viewport UV only for output 0 (%s)"), *Setting), bReadsViewportUV, OutputIndex == 0);
				UTEST_EQUAL(*FString::Printf(TEXT("ScreenPosition output reads the pixel position only for output 1 (%s)"), *Setting), bReadsPixelPosition, OutputIndex == 1);
			}

			// WorldPosition reads the translated position only when it is camera relative, and the absolute position only when it is not.
			const FString AbsoluteSource = TranslateOutput([](UMaterial& Owner) -> UMaterialExpression*
			{
				UMaterialExpressionWorldPosition* World = AddExpression<UMaterialExpressionWorldPosition>(Owner);
				World->WorldPositionShaderOffset = WPT_Default;
				return World;
			}, 0);
			const FString RelativeSource = TranslateOutput([](UMaterial& Owner) -> UMaterialExpression*
			{
				UMaterialExpressionWorldPosition* World = AddExpression<UMaterialExpressionWorldPosition>(Owner);
				World->WorldPositionShaderOffset = WPT_CameraRelativeNoOffsets;
				return World;
			}, 0);
			const TCHAR* Translated = TEXT("GetTranslatedWorldPosition_NoMaterialOffsets(Parameters)");
			const TCHAR* Absolute = TEXT("GetWorldPosition(Parameters)");
			UTEST_TRUE(*FString::Printf(TEXT("A camera relative WorldPosition reads the translated position (%s)"), *Setting), CountOf(RelativeSource, Translated) > CountOf(EmptySource, Translated));
			UTEST_TRUE(*FString::Printf(TEXT("A default offsets WorldPosition does not read the translated position (%s)"), *Setting), CountOf(AbsoluteSource, Translated) == CountOf(EmptySource, Translated));
			UTEST_TRUE(*FString::Printf(TEXT("A default offsets WorldPosition reads the absolute position (%s)"), *Setting), CountOf(AbsoluteSource, Absolute) > CountOf(EmptySource, Absolute));
			UTEST_TRUE(*FString::Printf(TEXT("A camera relative WorldPosition does not read the absolute position (%s)"), *Setting), CountOf(RelativeSource, Absolute) == CountOf(EmptySource, Absolute));
		}
	}

	// ActorPositionWS reports an error outside the surface, deferred decal and volume domains.
	{
		const TStrongObjectPtr<UMaterial> PostProcessMaterial = NewLegacyMaterial();
		PostProcessMaterial->MaterialDomain = MD_PostProcess;
		UMaterialExpressionActorPositionWS* PostProcessActor = AddExpression<UMaterialExpressionActorPositionWS>(*PostProcessMaterial);
		PostProcessMaterial->GetEditorOnlyData()->EmissiveColor.Connect(0, PostProcessActor);
		TArray<FString> Errors;
		TranslateLegacy(*this, *PostProcessMaterial, &Errors);
		UTEST_TRUE(TEXT("ActorPositionWS reports that it is only available in the surface and deferred decal domains"), Errors.ContainsByPredicate([](const FString& Error) { return Error.Contains(TEXT("Expression only available in the Surface and Deferred Decal material domains.")); }));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch3ViewTest,
	"System.Engine.Materials.Translation.Legacy.Batch3ViewExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch3ViewTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const auto CountOf = [](const FString& Source, const TCHAR* Fragment)
	{
		int32 Count = 0;
		for (int32 Position = Source.Find(Fragment, ESearchCase::CaseSensitive); Position != INDEX_NONE; Position = Source.Find(Fragment, ESearchCase::CaseSensitive, ESearchDir::FromStart, Position + 1))
		{
			++Count;
		}
		return Count;
	};

	// The first line of the source that holds the fragment and is not a comment, without its indentation, or an empty string.
	const auto FindLine = [](const FString& Source, const TCHAR* Fragment)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			const FString Trimmed = Line.TrimStartAndEnd();
			if (!Trimmed.StartsWith(TEXT("//")) && Trimmed.Contains(Fragment, ESearchCase::CaseSensitive))
			{
				return Trimmed;
			}
		}
		return FString();
	};

	// The translated source of a material whose roughness is set by Connect, or of the empty material.
	const auto TranslateWith = [this](TFunctionRef<void(UMaterial&)> Connect)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Connect(*Material);
		return TranslateLegacy(*this, *Material);
	};
	const auto ViewProperty = [](EMaterialExposedViewProperty Property, int32 OutputIndex)
	{
		return [Property, OutputIndex](UMaterial& Material)
		{
			UMaterialExpressionViewProperty* View = AddExpression<UMaterialExpressionViewProperty>(Material);
			View->Property = Property;
			Material.GetEditorOnlyData()->Roughness.Connect(0, AddComponent(Material, View, 0, OutputIndex));
		};
	};

	IConsoleVariable* AnalyticDeriv = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MaterialEditor.AnalyticDeriv"));
	UTEST_NOT_NULL(TEXT("The analytic derivative console variable exists"), AnalyticDeriv);
	const int32 PreviousAnalyticDeriv = AnalyticDeriv->GetInt();
	ON_SCOPE_EXIT { AnalyticDeriv->SetWithCurrentPriority(PreviousAnalyticDeriv); };

	// The template names some of the fragments itself, so a fragment counts only when the material with the expression has more of it
	// than the empty material.
	for (const int32 AnalyticDerivValue : { 1, 0 })
	{
		AnalyticDeriv->SetWithCurrentPriority(AnalyticDerivValue);
		UTEST_EQUAL(TEXT("The analytic derivative setting took effect"), AnalyticDeriv->GetInt(), AnalyticDerivValue);
		const FString Setting = FString::Printf(TEXT("analytic derivatives %d"), AnalyticDerivValue);
		const FString EmptySource = TranslateWith([](UMaterial&) {});
		UTEST_FALSE(*FString::Printf(TEXT("The legacy translation of the empty material produced source (%s)"), *Setting), EmptySource.IsEmpty());
		const auto Reads = [&](const FString& Source, const TCHAR* Fragment) { return CountOf(Source, Fragment) > CountOf(EmptySource, Fragment); };

		// The view property reads the field of view, and its inverse output divides it.
		const FString FieldOfViewSource = TranslateWith(ViewProperty(MEVP_FieldOfView, 0));
		UTEST_TRUE(*FString::Printf(TEXT("ViewProperty reads the field of view (%s)"), *Setting), Reads(FieldOfViewSource, TEXT("View.FieldOfViewWideAngles")));
		UTEST_FALSE(*FString::Printf(TEXT("The property output of ViewProperty does not divide (%s)"), *Setting), Reads(FieldOfViewSource, TEXT("/ ")));
		const FString InverseFieldOfViewSource = TranslateWith(ViewProperty(MEVP_FieldOfView, 1));
		// The division is one over a local, and that local is the one assigned from the field of view.
		const FString DivisionLine = FindLine(InverseFieldOfViewSource, TEXT(" / Local"));
		const int32 DivisorBegin = DivisionLine.Find(TEXT(" / Local"));
		const int32 DivisorEnd = DivisorBegin == INDEX_NONE ? INDEX_NONE : DivisionLine.Find(TEXT(")"), ESearchCase::CaseSensitive, ESearchDir::FromStart, DivisorBegin);
		UTEST_TRUE(*FString::Printf(TEXT("The inverse output of ViewProperty divides one by a local (%s)"), *Setting), DivisionLine.Contains(TEXT("1.00000000f")) && DivisorBegin != INDEX_NONE && DivisorEnd != INDEX_NONE);
		const FString DivisorName = DivisionLine.Mid(DivisorBegin + 3, DivisorEnd - DivisorBegin - 3);
		UTEST_TRUE(*FString::Printf(TEXT("The inverse output of ViewProperty divides one by the field of view (%s)"), *Setting),
			FindLine(InverseFieldOfViewSource, *FString::Printf(TEXT(" %s = "), *DivisorName)).Contains(TEXT("View.FieldOfViewWideAngles")));

		// The buffer size reads the view size, whatever its outputs, so that materials made when the buffer and the view differed keep working.
		const FString BufferSizeSource = TranslateWith(ViewProperty(MEVP_BufferSize, 0));
		UTEST_TRUE(*FString::Printf(TEXT("ViewProperty of the buffer size reads the view size (%s)"), *Setting), Reads(BufferSizeSource, TEXT("= View.ViewSizeAndInvSize.xy;")));
		UTEST_FALSE(*FString::Printf(TEXT("ViewProperty of the buffer size does not read the buffer size (%s)"), *Setting), Reads(BufferSizeSource, TEXT("View.BufferSizeAndInvSize")));
		const FString InverseBufferSizeSource = TranslateWith(ViewProperty(MEVP_BufferSize, 1));
		UTEST_TRUE(*FString::Printf(TEXT("The inverse output of the buffer size reads the inverse view size (%s)"), *Setting), Reads(InverseBufferSizeSource, TEXT("= View.ViewSizeAndInvSize.zw;")));

		// The viewport offset is the origin: it reads nothing from the view.
		const FString ViewportOffsetSource = TranslateWith(ViewProperty(MEVP_ViewportOffset, 0));
		UTEST_FALSE(*FString::Printf(TEXT("ViewProperty of the viewport offset reads nothing from the view (%s)"), *Setting), Reads(ViewportOffsetSource, TEXT("View.ViewRectMin")));
		const FString ZeroVectorSource = TranslateWith([](UMaterial& Material)
		{
			UMaterialExpressionConstant2Vector* Zero = AddExpression<UMaterialExpressionConstant2Vector>(Material);
			Zero->R = 0.0f;
			Zero->G = 0.0f;
			Material.GetEditorOnlyData()->Roughness.Connect(0, AddComponent(Material, Zero, 0));
		});
		const auto RoughnessLine = [](const FString& Source)
		{
			TArray<FString> Lines;
			Source.ParseIntoArrayLines(Lines);
			for (const FString& Line : Lines)
			{
				if (Line.Contains(TEXT("PixelMaterialInputs.Roughness =")))
				{
					return Line.TrimStartAndEnd();
				}
			}
			return FString();
		};
		UTEST_FALSE(*FString::Printf(TEXT("The roughness of the viewport offset is assigned (%s)"), *Setting), RoughnessLine(ViewportOffsetSource).IsEmpty());
		UTEST_TRUE(*FString::Printf(TEXT("ViewProperty of the viewport offset assigns the zero vector (%s)"), *Setting), RoughnessLine(ViewportOffsetSource).Contains(TEXT("MaterialFloat2(0.00000000f,0.00000000f)")));
		UTEST_TRUE(*FString::Printf(TEXT("The zero vector expression assigns the same constant (%s)"), *Setting), RoughnessLine(ZeroVectorSource).Contains(TEXT("MaterialFloat2(0.00000000f,0.00000000f)")));

		// The view size and the scene texel size read the size and the inverse size.
		const FString ViewSizeSource = TranslateWith([](UMaterial& Material)
		{
			Material.GetEditorOnlyData()->Roughness.Connect(0, AddComponent(Material, AddExpression<UMaterialExpressionViewSize>(Material), 0));
		});
		UTEST_TRUE(*FString::Printf(TEXT("ViewSize reads the view size (%s)"), *Setting), Reads(ViewSizeSource, TEXT("= View.ViewSizeAndInvSize.xy;")));
		const FString TexelSizeSource = TranslateWith([](UMaterial& Material)
		{
			Material.GetEditorOnlyData()->Roughness.Connect(0, AddComponent(Material, AddExpression<UMaterialExpressionSceneTexelSize>(Material), 0));
		});
		UTEST_TRUE(*FString::Printf(TEXT("SceneTexelSize reads the inverse view size (%s)"), *Setting), Reads(TexelSizeSource, TEXT("= View.ViewSizeAndInvSize.zw;")));

		// The eye adaptation inverse looks up its factor from the alpha and multiplies the light value by it. Both inputs come from other expressions here
		// so that the product is not folded to a constant.
		const FString InverseSource = TranslateWith([](UMaterial& Material)
		{
			UMaterialExpressionEyeAdaptationInverse* Inverse = AddExpression<UMaterialExpressionEyeAdaptationInverse>(Material);
			Inverse->LightValueInput.Connect(0, AddExpression<UMaterialExpressionPixelNormalWS>(Material));
			Inverse->AlphaInput.Connect(0, AddExpression<UMaterialExpressionPixelDepth>(Material));
			Material.GetEditorOnlyData()->Roughness.Connect(0, AddComponent(Material, Inverse, 0));
		});
		// The lookup reads the connected alpha, which is the pixel depth, directly or through the local variable that holds it.
		// With analytic derivatives the depth is reached through a chain of locals, so follow the locals the line reads.
		FString Line = FindLine(InverseSource, TEXT("EyeAdaptationInverseLookup("));
		bool bLookupReadsDepth = false;
		for (int32 Hop = 0; Hop < 4 && !bLookupReadsDepth && !Line.IsEmpty(); ++Hop)
		{
			bLookupReadsDepth = Line.Contains(TEXT("GetPixelDepth(Parameters)"));
			const TCHAR* LocalPrefix = TEXT("DERIV_BASE_VALUE(");
			const int32 LocalBegin = Line.Find(LocalPrefix);
			const int32 NameBegin = LocalBegin + FCString::Strlen(LocalPrefix);
			const int32 NameEnd = LocalBegin == INDEX_NONE ? INDEX_NONE : Line.Find(TEXT(")"), ESearchCase::CaseSensitive, ESearchDir::FromStart, NameBegin);
			Line = NameEnd == INDEX_NONE ? FString() : FindLine(InverseSource, *FString::Printf(TEXT(" %s = "), *Line.Mid(NameBegin, NameEnd - NameBegin)));
		}
		UTEST_TRUE(*FString::Printf(TEXT("EyeAdaptationInverse looks up its factor from the alpha (%s)"), *Setting), bLookupReadsDepth);
		UTEST_TRUE(*FString::Printf(TEXT("EyeAdaptationInverse looks up its factor (%s)"), *Setting), Reads(InverseSource, TEXT("EyeAdaptationInverseLookup(")));
		UTEST_TRUE(*FString::Printf(TEXT("EyeAdaptationInverse multiplies the light value (%s)"), *Setting), Reads(InverseSource, TEXT("Parameters.WorldNormal * ")));

		// The eye adaptation is read next to a pixel depth, which keeps the product in the source; the depth alone gives the baseline.
		const FString DepthSource = TranslateWith([](UMaterial& Material)
		{
			Material.GetEditorOnlyData()->Roughness.Connect(0, AddExpression<UMaterialExpressionPixelDepth>(Material));
		});
		const FString EyeAdaptationSource = TranslateWith([](UMaterial& Material)
		{
			UMaterialExpressionMultiply* Product = AddExpression<UMaterialExpressionMultiply>(Material);
			Product->A.Connect(0, AddExpression<UMaterialExpressionPixelDepth>(Material));
			Product->B.Connect(0, AddExpression<UMaterialExpressionEyeAdaptation>(Material));
			Material.GetEditorOnlyData()->Roughness.Connect(0, Product);
		});
		UTEST_TRUE(*FString::Printf(TEXT("EyeAdaptation is read by the material (%s)"), *Setting), CountOf(EyeAdaptationSource, TEXT("EyeAdaptationLookup()")) > CountOf(DepthSource, TEXT("EyeAdaptationLookup()")));
		UTEST_EQUAL(*FString::Printf(TEXT("EyeAdaptation does not look up the inverse (%s)"), *Setting), CountOf(EyeAdaptationSource, TEXT("EyeAdaptationInverseLookup(")), CountOf(DepthSource, TEXT("EyeAdaptationInverseLookup(")));
	}
	return true;
}

// The legacy translator runs the Compile of the light and sky expressions, which moved to translation partials. An expression left out of
// the translation, or compiled to another HLSL function, drops its call from the source.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch3LightTest,
	"System.Engine.Materials.Translation.Legacy.Batch3LightExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch3LightTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const auto CountOf = [](const FString& Source, const TCHAR* Fragment)
	{
		int32 Count = 0;
		for (int32 Position = Source.Find(Fragment, ESearchCase::CaseSensitive); Position != INDEX_NONE; Position = Source.Find(Fragment, ESearchCase::CaseSensitive, ESearchDir::FromStart, Position + 1))
		{
			++Count;
		}
		return Count;
	};

	// The first line of the source that holds the fragment and is not a comment, without its indentation, or an empty string.
	const auto FindLine = [](const FString& Source, const TCHAR* Fragment)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			const FString Trimmed = Line.TrimStartAndEnd();
			if (!Trimmed.StartsWith(TEXT("//")) && Trimmed.Contains(Fragment, ESearchCase::CaseSensitive))
			{
				return Trimmed;
			}
		}
		return FString();
	};

	// The first line of the source, without its indentation, that assigns a local from a call of the function, or an empty string. The
	// template names the functions too, in their definitions, so only the assignments in the body count.
	const auto CallLine = [](const FString& Source, const FString& Function)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			const FString Trimmed = Line.TrimStartAndEnd();
			if (Trimmed.StartsWith(TEXT("MaterialFloat")) && Trimmed.Contains(TEXT(" = ") + Function + TEXT("(")))
			{
				return Trimmed;
			}
		}
		return FString();
	};

	// The translated source of a material whose roughness is a component of the expression the callback adds, or of the empty material.
	const auto TranslateWith = [this](TFunctionRef<UMaterialExpression*(UMaterial&)> AddExpressionToTest)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		if (UMaterialExpression* Expression = AddExpressionToTest(*Material))
		{
			Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Expression, 0));
		}
		return TranslateLegacy(*this, *Material);
	};
	const FString EmptySource = TranslateWith([](UMaterial&) -> UMaterialExpression* { return nullptr; });
	UTEST_FALSE(TEXT("The legacy translation of the empty material produced source"), EmptySource.IsEmpty());
	const auto Reads = [&](const FString& Source, const TCHAR* Fragment) { return CountOf(Source, Fragment) > CountOf(EmptySource, Fragment); };

	// The light vector is only available in the light function domain, whose output is the emissive color.
	const auto LightFunctionSource = [&](bool bWithLightVector)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->MaterialDomain = MD_LightFunction;
		if (bWithLightVector)
		{
			Material->GetEditorOnlyData()->EmissiveColor.Connect(0, AddExpression<UMaterialExpressionLightVector>(*Material));
		}
		return TranslateLegacy(*this, *Material);
	};
	const FString EmptyLightFunctionSource = LightFunctionSource(false);
	UTEST_FALSE(TEXT("The legacy translation of the empty light function produced source"), EmptyLightFunctionSource.IsEmpty());
	// The light function reads the light vector of the pass, which the atmospheric light vector does not do.
	const FString LightVectorSource = LightFunctionSource(true);
	UTEST_TRUE(TEXT("LightVector reads the light vector of the light function"), CountOf(LightVectorSource, TEXT("return Parameters.LightVector;")) > CountOf(EmptyLightFunctionSource, TEXT("return Parameters.LightVector;")));
	UTEST_EQUAL(TEXT("LightVector does not read the atmospheric light vector"), CountOf(LightVectorSource, TEXT("MaterialExpressionAtmosphericLightVector(Parameters)")), CountOf(EmptyLightFunctionSource, TEXT("MaterialExpressionAtmosphericLightVector(Parameters)")));

	const FString FogSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionAtmosphericFogColor>(Material); });
	UTEST_TRUE(TEXT("The deprecated AtmosphericFogColor falls through to the aerial perspective"), CallLine(FogSource, TEXT("MaterialExpressionSkyAtmosphereAerialPerspective")).Contains(TEXT("(Parameters, ")));

	const FString AerialSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSkyAtmosphereAerialPerspective>(Material); });
	UTEST_TRUE(TEXT("SkyAtmosphereAerialPerspective reads the aerial perspective"), CallLine(AerialSource, TEXT("MaterialExpressionSkyAtmosphereAerialPerspective")).Contains(TEXT("(Parameters, ")));

	const FString IlluminanceSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionSkyAtmosphereLightIlluminance* Illuminance = AddExpression<UMaterialExpressionSkyAtmosphereLightIlluminance>(Material);
		Illuminance->LightIndex = 1;
		return Illuminance;
	});
	UTEST_TRUE(TEXT("SkyAtmosphereLightIlluminance reads the illuminance of its light"), CallLine(IlluminanceSource, TEXT("MaterialExpressionSkyAtmosphereLightIlluminance")).Contains(TEXT("(Parameters, ")) && CallLine(IlluminanceSource, TEXT("MaterialExpressionSkyAtmosphereLightIlluminance")).Contains(TEXT(", 1)")));

	const FString OnGroundSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionSkyAtmosphereLightIlluminanceOnGround* OnGround = AddExpression<UMaterialExpressionSkyAtmosphereLightIlluminanceOnGround>(Material);
		OnGround->LightIndex = 1;
		return OnGround;
	});
	UTEST_TRUE(TEXT("SkyAtmosphereLightIlluminanceOnGround reads the illuminance of its light"), CallLine(OnGroundSource, TEXT("MaterialExpressionSkyAtmosphereLightIlluminanceOnGround")).Contains(TEXT("(Parameters, 1)")));

	const FString DirectionSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionSkyAtmosphereLightDirection* Direction = AddExpression<UMaterialExpressionSkyAtmosphereLightDirection>(Material);
		Direction->LightIndex = 1;
		return Direction;
	});
	UTEST_TRUE(TEXT("SkyAtmosphereLightDirection reads the direction of its light"), CallLine(DirectionSource, TEXT("MaterialExpressionSkyAtmosphereLightDirection")).Contains(TEXT("(Parameters, 1)")));

	const FString DiskSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionSkyAtmosphereLightDiskLuminance* Disk = AddExpression<UMaterialExpressionSkyAtmosphereLightDiskLuminance>(Material);
		Disk->LightIndex = 1;
		return Disk;
	});
	const FString DiskCall = CallLine(DiskSource, TEXT("MaterialExpressionSkyAtmosphereLightDiskLuminance"));
	UTEST_TRUE(TEXT("SkyAtmosphereLightDiskLuminance reads the disk luminance of its light"), DiskCall.Contains(TEXT("(Parameters, 1, ")));
	UTEST_TRUE(TEXT("SkyAtmosphereLightDiskLuminance keeps the disk angle and does not conserve the energy without an override"), DiskCall.Contains(TEXT("(Parameters, 1, -1.00000000f, false)")));

	UTEST_TRUE(TEXT("SkyAtmosphereViewLuminance reads the view luminance"), CallLine(TranslateWith([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSkyAtmosphereViewLuminance>(Material); }), TEXT("MaterialExpressionSkyAtmosphereViewLuminance")).Contains(TEXT("(Parameters, ")));
	// A connected direction is the one the view luminance looks along.
	const FString ConnectedViewSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionSkyAtmosphereViewLuminance* View = AddExpression<UMaterialExpressionSkyAtmosphereViewLuminance>(Material);
		UMaterialExpressionConstant3Vector* Direction = AddExpression<UMaterialExpressionConstant3Vector>(Material);
		Direction->Constant = FLinearColor(0.0f, 1.0f, 0.0f);
		// WorldDirection is private, so reach it through reflection.
		const FStructProperty* DirectionProperty = CastField<FStructProperty>(View->GetClass()->FindPropertyByName(TEXT("WorldDirection")));
		DirectionProperty->ContainerPtrToValuePtr<FExpressionInput>(View)->Connect(0, Direction);
		return View;
	});
	UTEST_TRUE(TEXT("SkyAtmosphereViewLuminance passes the connected direction"), CallLine(ConnectedViewSource, TEXT("MaterialExpressionSkyAtmosphereViewLuminance")).Contains(TEXT("(Parameters, MaterialFloat3(0.00000000f,1.00000000f,0.00000000f).rgb)")));
	UTEST_TRUE(TEXT("SkyAtmosphereDistantLightScatteredLuminance reads the scattered luminance"), CallLine(TranslateWith([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSkyAtmosphereDistantLightScatteredLuminance>(Material); }), TEXT("MaterialExpressionSkyAtmosphereDistantLightScatteredLuminance")).Contains(TEXT("(Parameters)")));

	// The main directional light has an output for the illuminance and one for the direction.
	const auto MainLightSource = [&](int32 OutputIndex)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionMainDirectionalLight* Light = AddExpression<UMaterialExpressionMainDirectionalLight>(*Material);
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Light, 0, OutputIndex));
		return TranslateLegacy(*this, *Material);
	};
	const FString IlluminanceOutputSource = MainLightSource(0);
	const FString DirectionOutputSource = MainLightSource(1);
	UTEST_TRUE(TEXT("The illuminance output of MainDirectionalLight reads the illuminance"), Reads(IlluminanceOutputSource, TEXT("MaterialExpressionMainDirectionalLightIlluminance()")));
	UTEST_FALSE(TEXT("The illuminance output of MainDirectionalLight does not read the direction"), Reads(IlluminanceOutputSource, TEXT("MaterialExpressionMainDirectionalLightDirection()")));
	UTEST_TRUE(TEXT("The direction output of MainDirectionalLight reads the direction"), Reads(DirectionOutputSource, TEXT("MaterialExpressionMainDirectionalLightDirection()")));
	UTEST_FALSE(TEXT("The direction output of MainDirectionalLight does not read the illuminance"), Reads(DirectionOutputSource, TEXT("MaterialExpressionMainDirectionalLightIlluminance()")));

	// The environment map sample reads the connected roughness, and a default direction and roughness without inputs.
	const FString DefaultEnvMapSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSkyLightEnvMapSample>(Material); });
	UTEST_TRUE(TEXT("SkyLightEnvMapSample samples up with zero roughness without inputs"), CallLine(DefaultEnvMapSource, TEXT("MaterialExpressionSkyLightEnvMapSample")).Contains(TEXT("(MaterialFloat3(0.00000000f,0.00000000f,1.00000000f), 0.00000000f)")));
	const FString RoughEnvMapSource = TranslateWith([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionSkyLightEnvMapSample* Sample = AddExpression<UMaterialExpressionSkyLightEnvMapSample>(Material);
		UMaterialExpressionConstant* Roughness = AddExpression<UMaterialExpressionConstant>(Material);
		Roughness->R = 0.75f;
		Sample->Roughness.Connect(0, Roughness);
		return Sample;
	});
	UTEST_TRUE(TEXT("SkyLightEnvMapSample passes the connected roughness as the second argument"), CallLine(RoughEnvMapSource, TEXT("MaterialExpressionSkyLightEnvMapSample")).Contains(TEXT("(MaterialFloat3(0.00000000f,0.00000000f,1.00000000f), 0.75000000f)")));

	return true;
}

// The legacy translator runs the Compile of the effect expressions, which moved to translation partials. An expression left out of
// the translation, or compiled to another HLSL function, drops its code from the source.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch3EffectTest,
	"System.Engine.Materials.Translation.Legacy.Batch3EffectExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch3EffectTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	// The expected local names and DERIV_BASE_VALUE wrappers below are the ones of the analytic derivative translation, so pin it.
	IConsoleVariable* AnalyticDeriv = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MaterialEditor.AnalyticDeriv"));
	UTEST_NOT_NULL(TEXT("The analytic derivative console variable exists"), AnalyticDeriv);
	const int32 PreviousAnalyticDeriv = AnalyticDeriv->GetInt();
	ON_SCOPE_EXIT { AnalyticDeriv->SetWithCurrentPriority(PreviousAnalyticDeriv); };
	AnalyticDeriv->SetWithCurrentPriority(1);
	UTEST_EQUAL(TEXT("The analytic derivative setting took effect"), AnalyticDeriv->GetInt(), 1);

	// The lightmap UVs and the AO mask only compile for shader platforms with the SM5 feature level or above.
	const bool bSupportsSM5Inputs = GetMaxSupportedFeatureLevel(GMaxRHIShaderPlatform) >= ERHIFeatureLevel::SM5;

	const auto TranslateOutput = [this](TFunctionRef<UMaterialExpression*(UMaterial&)> AddExpressionToTest, int32 OutputIndex)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		if (UMaterialExpression* Expression = AddExpressionToTest(*Material))
		{
			Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Expression, 0, OutputIndex));
		}
		return TranslateLegacy(*this, *Material);
	};
	const FString EmptySource = TranslateOutput([](UMaterial&) -> UMaterialExpression* { return nullptr; }, 0);
	UTEST_FALSE(TEXT("The legacy translation of the empty material produced source"), EmptySource.IsEmpty());

	// The first line of the source, without its indentation, that assigns a local from a call of the function, or an empty string. The
	// template names the functions too, in their definitions, so only the assignments in the body count.
	const auto CallLine = [](const FString& Source, const FString& Function)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			const FString Trimmed = Line.TrimStartAndEnd();
			if (Trimmed.StartsWith(TEXT("MaterialFloat")) && Trimmed.Contains(TEXT(" = ") + Function + TEXT("(")))
			{
				return Trimmed;
			}
		}
		return FString();
	};
	const auto HasLine = [](const FString& Source, const FString& Expected)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			if (Line.TrimStartAndEnd() == Expected)
			{
				return true;
			}
		}
		return false;
	};

	// The depth of field function reads the pixel depth without a depth input, and passes the function value.
	const FString DepthOfFieldSource = TranslateOutput([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionDepthOfFieldFunction>(Material); }, 0);
	UTEST_TRUE(TEXT("DepthOfFieldFunction reads the pixel depth without a depth input"), HasLine(DepthOfFieldSource, TEXT("MaterialFloat Local1 = GetPixelDepth(Parameters);")));
	UTEST_EQUAL(TEXT("DepthOfFieldFunction passes the pixel depth and the function value"), CallLine(DepthOfFieldSource, TEXT("MaterialExpressionDepthOfFieldFunction")), FString(TEXT("MaterialFloat Local2 = MaterialExpressionDepthOfFieldFunction(DERIV_BASE_VALUE(Local1), 0);")));
	const FString ConnectedDepthSource = TranslateOutput([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionDepthOfFieldFunction* DepthOfField = AddExpression<UMaterialExpressionDepthOfFieldFunction>(Material);
		UMaterialExpressionConstant* Depth = AddExpression<UMaterialExpressionConstant>(Material);
		Depth->R = 0.25f;
		DepthOfField->Depth.Connect(0, Depth);
		DepthOfField->FunctionValue = TDOF_FarMask;
		return DepthOfField;
	}, 0);
	UTEST_EQUAL(TEXT("DepthOfFieldFunction passes the connected depth and the function value"), CallLine(ConnectedDepthSource, TEXT("MaterialExpressionDepthOfFieldFunction")), FString(TEXT("MaterialFloat Local1 = MaterialExpressionDepthOfFieldFunction(0.25000000f, 2);")));
	UTEST_FALSE(TEXT("DepthOfFieldFunction with a connected depth does not read the pixel depth"), HasLine(ConnectedDepthSource, TEXT("MaterialFloat Local1 = GetPixelDepth(Parameters);")));

	UTEST_TRUE(TEXT("DistanceCullFade reads the distance cull fade"), HasLine(TranslateOutput([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionDistanceCullFade>(Material); }, 0), TEXT("PixelMaterialInputs.Roughness = GetDistanceCullFade().r;")));

	// The constant bit index is used only when no bit index is connected.
	UTEST_EQUAL(TEXT("PostVolumeUserFlagTest passes the constant bit index"), CallLine(TranslateOutput([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionPostVolumeUserFlagTest* Flag = AddExpression<UMaterialExpressionPostVolumeUserFlagTest>(Material);
		Flag->ConstBitIndex = 5;
		return Flag;
	}, 0), TEXT("PostVolumeUserFlagTest")), FString(TEXT("MaterialFloat Local1 = PostVolumeUserFlagTest(5.00000000f);")));
	UTEST_EQUAL(TEXT("PostVolumeUserFlagTest passes the connected bit index"), CallLine(TranslateOutput([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionPostVolumeUserFlagTest* Flag = AddExpression<UMaterialExpressionPostVolumeUserFlagTest>(Material);
		Flag->ConstBitIndex = 5;
		UMaterialExpressionConstant* BitIndex = AddExpression<UMaterialExpressionConstant>(Material);
		BitIndex->R = 2.0f;
		Flag->BitIndex.Connect(0, BitIndex);
		return Flag;
	}, 0), TEXT("PostVolumeUserFlagTest")), FString(TEXT("MaterialFloat Local1 = PostVolumeUserFlagTest(2.00000000f);")));

	const FString MapARSource = TranslateOutput([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMapARPassthroughCameraUV* Map = AddExpression<UMaterialExpressionMapARPassthroughCameraUV>(Material);
		UMaterialExpressionConstant* Coordinates = AddExpression<UMaterialExpressionConstant>(Material);
		Coordinates->R = 0.25f;
		Map->Coordinates.Connect(0, Coordinates);
		return Map;
	}, 0);
	UTEST_TRUE(TEXT("MapARPassthroughCameraUV interpolates the camera UVs by the coordinates"), HasLine(MapARSource, TEXT("MaterialFloat4 Local1 = lerp(ResolvedView.XRPassthroughCameraUVs[0],ResolvedView.XRPassthroughCameraUVs[1],0.25000000f.r);")));

	if (bSupportsSM5Inputs)
	{
	UTEST_TRUE(TEXT("LightmapUVs reads the lightmap UVs"), HasLine(TranslateOutput([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionLightmapUVs>(Material); }, 0), TEXT("MaterialFloat2 Local1 = GetLightmapUVs(Parameters);")));
	UTEST_TRUE(TEXT("PrecomputedAOMask reads the AO material mask"), HasLine(TranslateOutput([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionPrecomputedAOMask>(Material); }, 0), TEXT("MaterialFloat Local1 = Parameters.AOMaterialMask;")));
	}
	else
	{
		AddInfo(TEXT("The shader platform is below SM5, so the LightmapUVs and PrecomputedAOMask translations are not checked."));
	}

	// Each output of the cloud sample reads another attribute.
	const TCHAR* CloudCalls[] =
	{
		TEXT("MaterialExpressionCloudSampleAltitude"),
		TEXT("MaterialExpressionCloudSampleAltitudeInLayer"),
		TEXT("MaterialExpressionCloudSampleNormAltitudeInLayer"),
		TEXT("MaterialExpressionVolumeSampleShadowSampleDistance"),
	};
	for (int32 OutputIndex = 0; OutputIndex < UE_ARRAY_COUNT(CloudCalls); ++OutputIndex)
	{
		const FString CloudSource = TranslateOutput([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionCloudSampleAttribute>(Material); }, OutputIndex);
		UTEST_EQUAL(*FString::Printf(TEXT("CloudSampleAttribute output %d reads its attribute"), OutputIndex), CallLine(CloudSource, CloudCalls[OutputIndex]), FString::Printf(TEXT("MaterialFloat Local1 = %s(Parameters);"), CloudCalls[OutputIndex]));
	}

	// The two outputs of the volumetric input are the same density, as float3 and as float4.
	UTEST_EQUAL(TEXT("VolumetricAdvancedMaterialInput output 0 reads the density as float3"), CallLine(TranslateOutput([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionVolumetricAdvancedMaterialInput>(Material); }, 0), TEXT("MaterialExpressionVolumeSampleConservativeDensity")), FString(TEXT("MaterialFloat3 Local1 = MaterialExpressionVolumeSampleConservativeDensity(Parameters).xyz;")));
	UTEST_EQUAL(TEXT("VolumetricAdvancedMaterialInput output 1 reads the density as float4"), CallLine(TranslateOutput([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionVolumetricAdvancedMaterialInput>(Material); }, 1), TEXT("MaterialExpressionVolumeSampleConservativeDensity")), FString(TEXT("MaterialFloat4 Local1 = MaterialExpressionVolumeSampleConservativeDensity(Parameters);")));

	return true;
}

// The legacy translator runs the Compile of the object and primitive expressions, which moved to translation partials.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch3ObjectTest,
	"System.Engine.Materials.Translation.Legacy.Batch3ObjectExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch3ObjectTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const auto TranslateOutput = [this](TFunctionRef<UMaterialExpression*(UMaterial&)> AddExpressionToTest, int32 OutputIndex)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		if (UMaterialExpression* Expression = AddExpressionToTest(*Material))
		{
			Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Expression, 0, OutputIndex));
		}
		return TranslateLegacy(*this, *Material);
	};
	const auto HasLine = [](const FString& Source, const FString& Expected)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			if (Line.TrimStartAndEnd() == Expected)
			{
				return true;
			}
		}
		return false;
	};
	// The roughness reads output OutputIndex of the expression, which the legacy translation emits as one assignment.
	const auto ExpectRoughness = [&](const TCHAR* Name, TFunctionRef<UMaterialExpression*(UMaterial&)> AddExpressionToTest, int32 OutputIndex, const TCHAR* Expected)
	{
		const FString Source = TranslateOutput(AddExpressionToTest, OutputIndex);
		TestTrue(*FString::Printf(TEXT("%s output %d reads %s"), Name, OutputIndex, Expected), HasLine(Source, FString::Printf(TEXT("PixelMaterialInputs.Roughness = %s;"), Expected)));
	};

	ExpectRoughness(TEXT("ObjectRadius"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionObjectRadius>(M); }, 0, TEXT("GetPrimitiveData(Parameters).ObjectRadius.r"));
	ExpectRoughness(TEXT("ObjectBounds"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionObjectBounds>(M); }, 0, TEXT("float3(GetPrimitiveData(Parameters).ObjectBoundsX, GetPrimitiveData(Parameters).ObjectBoundsY, GetPrimitiveData(Parameters).ObjectBoundsZ).r"));
	ExpectRoughness(TEXT("ObjectOrientation"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionObjectOrientation>(M); }, 0, TEXT("GetObjectOrientation(Parameters).r"));

	// The four bounds outputs are half extents, extents, minimum and maximum.
	const TCHAR* ObjectLocalBoundsCode[] =
	{
		TEXT("((GetPrimitiveData(Parameters).LocalObjectBoundsMax - GetPrimitiveData(Parameters).LocalObjectBoundsMin) / 2.0f).rgb.r"),
		TEXT("(GetPrimitiveData(Parameters).LocalObjectBoundsMax - GetPrimitiveData(Parameters).LocalObjectBoundsMin).rgb.r"),
		TEXT("GetPrimitiveData(Parameters).LocalObjectBoundsMin.rgb.r"),
		TEXT("GetPrimitiveData(Parameters).LocalObjectBoundsMax.rgb.r"),
	};
	const TCHAR* PreSkinnedLocalBoundsCode[] =
	{
		TEXT("((GetPrimitiveData(Parameters).PreSkinnedLocalBoundsMax - GetPrimitiveData(Parameters).PreSkinnedLocalBoundsMin) / 2.0f).rgb.r"),
		TEXT("(GetPrimitiveData(Parameters).PreSkinnedLocalBoundsMax - GetPrimitiveData(Parameters).PreSkinnedLocalBoundsMin).rgb.r"),
		TEXT("GetPrimitiveData(Parameters).PreSkinnedLocalBoundsMin.rgb.r"),
		TEXT("GetPrimitiveData(Parameters).PreSkinnedLocalBoundsMax.rgb.r"),
	};
	const TCHAR* InstanceLocalBoundsCode[] =
	{
		TEXT("(GetPrimitiveData(Parameters).InstanceLocalBoundsExtent).rgb.r"),
		TEXT("(GetPrimitiveData(Parameters).InstanceLocalBoundsExtent * 2.0f).rgb.r"),
		TEXT("(GetPrimitiveData(Parameters).InstanceLocalBoundsCenter - GetPrimitiveData(Parameters).InstanceLocalBoundsExtent).rgb.r"),
		TEXT("(GetPrimitiveData(Parameters).InstanceLocalBoundsCenter + GetPrimitiveData(Parameters).InstanceLocalBoundsExtent).rgb.r"),
	};
	for (int32 OutputIndex = 0; OutputIndex < 4; ++OutputIndex)
	{
		ExpectRoughness(TEXT("ObjectLocalBounds"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionObjectLocalBounds>(M); }, OutputIndex, ObjectLocalBoundsCode[OutputIndex]);
		ExpectRoughness(TEXT("PreSkinnedLocalBounds"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionPreSkinnedLocalBounds>(M); }, OutputIndex, PreSkinnedLocalBoundsCode[OutputIndex]);
		ExpectRoughness(TEXT("Bounds (instance local)"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionBounds>(M); }, OutputIndex, InstanceLocalBoundsCode[OutputIndex]);
		ExpectRoughness(TEXT("Bounds (object local)"), [](UMaterial& M) -> UMaterialExpression*
		{
			UMaterialExpressionBounds* Bounds = AddExpression<UMaterialExpressionBounds>(M);
			Bounds->Type = MEILB_ObjectLocal;
			return Bounds;
		}, OutputIndex, ObjectLocalBoundsCode[OutputIndex]);
		ExpectRoughness(TEXT("Bounds (pre-skinned local)"), [](UMaterial& M) -> UMaterialExpression*
		{
			UMaterialExpressionBounds* Bounds = AddExpression<UMaterialExpressionBounds>(M);
			Bounds->Type = MEILB_PreSkinnedLocal;
			return Bounds;
		}, OutputIndex, PreSkinnedLocalBoundsCode[OutputIndex]);
	}

	// The bounds are not available to decals.
	const auto ExpectDecalError = [this](const TCHAR* Name, TFunctionRef<UMaterialExpression*(UMaterial&)> AddExpressionToTest)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->MaterialDomain = MD_DeferredDecal;
		Material->BlendMode = BLEND_Translucent;
		UMaterialExpression* Expression = AddExpressionToTest(*Material);
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Expression, 0, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(*FString::Printf(TEXT("%s reports that it is not available in the deferred decal domain"), Name), Errors.ContainsByPredicate([](const FString& Error) { return Error.Contains(TEXT("Expression not available in the deferred decal material domain.")); }));
	};
	ExpectDecalError(TEXT("ObjectLocalBounds"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionObjectLocalBounds>(M); });
	ExpectDecalError(TEXT("Bounds"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionBounds>(M); });
	ExpectDecalError(TEXT("PreSkinnedLocalBounds"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionPreSkinnedLocalBounds>(M); });

	// The per instance expressions pass the index and the default, a connected input replaces the default.
	ExpectRoughness(TEXT("PerInstanceFadeAmount"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionPerInstanceFadeAmount>(M); }, 0, TEXT("GetPerInstanceFadeAmount(Parameters).r"));
	ExpectRoughness(TEXT("PerInstanceRandom"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionPerInstanceRandom>(M); }, 0, TEXT("GetPerInstanceRandom(Parameters).r"));
	ExpectRoughness(TEXT("PerInstanceCustomData"), [](UMaterial& M) -> UMaterialExpression*
	{
		UMaterialExpressionPerInstanceCustomData* CustomData = AddExpression<UMaterialExpressionPerInstanceCustomData>(M);
		CustomData->DataIndex = 3;
		CustomData->ConstDefaultValue = 0.5f;
		return CustomData;
	}, 0, TEXT("GetPerInstanceCustomData(Parameters, 3, 0.50000000f).r"));
	ExpectRoughness(TEXT("PerInstanceCustomData with a connected default"), [](UMaterial& M) -> UMaterialExpression*
	{
		UMaterialExpressionPerInstanceCustomData* CustomData = AddExpression<UMaterialExpressionPerInstanceCustomData>(M);
		UMaterialExpressionConstant* Default = AddExpression<UMaterialExpressionConstant>(M);
		Default->R = 0.25f;
		CustomData->DefaultValue.Connect(0, Default);
		CustomData->DataIndex = 1;
		return CustomData;
	}, 0, TEXT("GetPerInstanceCustomData(Parameters, 1, 0.25000000f).r"));
	ExpectRoughness(TEXT("PerInstanceCustomData3Vector"), [](UMaterial& M) -> UMaterialExpression*
	{
		UMaterialExpressionPerInstanceCustomData3Vector* CustomData = AddExpression<UMaterialExpressionPerInstanceCustomData3Vector>(M);
		CustomData->DataIndex = 4;
		CustomData->ConstDefaultValue = FLinearColor(0.25f, 0.5f, 0.75f);
		return CustomData;
	}, 0, TEXT("GetPerInstanceCustomData3Vector(Parameters, 4, MaterialFloat3(0.25000000f,0.50000000f,0.75000000f)).r"));

	// The primitive data reads the selected property, and reports a property it does not know.
	{
		const FName Selected = GetDefault<UMaterialExpressionPrimitiveData>()->ExternalCodeIdentifiers.Last();
		const FString SelectedName = Selected.ToString();
		const FString Source = TranslateOutput([Selected](UMaterial& M) -> UMaterialExpression*
		{
			UMaterialExpressionPrimitiveData* PrimitiveData = AddExpression<UMaterialExpressionPrimitiveData>(M);
			PrimitiveData->SelectedPrimitiveProperty = Selected;
			return PrimitiveData;
		}, 0);
		TestEqual(TEXT("PrimitiveData selects the last identifier"), SelectedName, FString(TEXT("DeterminantSign")));
		TestTrue(TEXT("PrimitiveData reads the selected property"), Source.Contains(TEXT("= GetPrimitive_DeterminantSign_FromFlags(GetPrimitiveData(Parameters).Flags);")));

		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionPrimitiveData* Bad = AddExpression<UMaterialExpressionPrimitiveData>(*Material);
		Bad->SelectedPrimitiveProperty = FName(TEXT("NotAPrimitiveProperty"));
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Bad, 0, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("PrimitiveData reports an unknown property"), Errors.ContainsByPredicate([](const FString& Error) { return Error.Contains(TEXT("PrimitiveData: identifier 'NotAPrimitiveProperty' not found in BaseMaterialExpressions.ini")); }));
	}

	return true;
}

// The legacy translator runs the Compile of the particle expressions, which moved to translation partials.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch3ParticleTest,
	"System.Engine.Materials.Translation.Legacy.Batch3ParticleExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch3ParticleTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	// The roughness reads output OutputIndex of the expression, which the legacy translation emits as one assignment.
	const auto ExpectRoughness = [this](const TCHAR* Name, TFunctionRef<UMaterialExpression*(UMaterial&)> AddExpressionToTest, int32 OutputIndex, const TCHAR* Expected)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, AddExpressionToTest(*Material), 0, OutputIndex));
		const FString Source = TranslateLegacy(*this, *Material);

		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		FString Found;
		for (const FString& Line : Lines)
		{
			if (Line.TrimStart().StartsWith(TEXT("PixelMaterialInputs.Roughness = ")))
			{
				Found = Line.TrimStartAndEnd();
			}
		}
		const FString ExpectedLine = FString::Printf(TEXT("PixelMaterialInputs.Roughness = %s;"), Expected);
		TestEqual(*FString::Printf(TEXT("%s output %d reads the roughness"), Name, OutputIndex), Found, ExpectedLine);
	};

	ExpectRoughness(TEXT("ParticleRandom"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleRandom>(M); }, 0, TEXT("Parameters.Particle.Random.r"));
	ExpectRoughness(TEXT("ParticleRelativeTime"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleRelativeTime>(M); }, 0, TEXT("Parameters.Particle.RelativeTime.r"));
	ExpectRoughness(TEXT("ParticleMotionBlurFade"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleMotionBlurFade>(M); }, 0, TEXT("Parameters.Particle.MotionBlurFade.r"));
	ExpectRoughness(TEXT("ParticleSpeed"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleSpeed>(M); }, 0, TEXT("Parameters.Particle.Velocity.w.r"));
	ExpectRoughness(TEXT("ParticleDirection"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleDirection>(M); }, 0, TEXT("Parameters.Particle.Velocity.xyz.r"));
	ExpectRoughness(TEXT("ParticleSize"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleSize>(M); }, 0, TEXT("Parameters.Particle.Size.r"));
	ExpectRoughness(TEXT("ParticleRadius"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleRadius>(M); }, 0, TEXT("max(Parameters.Particle.TranslatedWorldPositionAndSize.w, .001f).r"));
	ExpectRoughness(TEXT("ParticleSpriteRotation"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleSpriteRotation>(M); }, 0, TEXT("float2(Parameters.Particle.SpriteRotation, Parameters.Particle.SpriteRotation * 57.2957795131f).r.r"));
	ExpectRoughness(TEXT("ParticleSpriteRotation degrees"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleSpriteRotation>(M); }, 1, TEXT("float2(Parameters.Particle.SpriteRotation, Parameters.Particle.SpriteRotation * 57.2957795131f).g.r"));
	ExpectRoughness(TEXT("ParticleColor"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleColor>(M); }, 0, TEXT("Parameters.Particle.Color.rgb.r"));
	ExpectRoughness(TEXT("ParticleColor alpha"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionParticleColor>(M); }, 4, TEXT("Parameters.Particle.Color.a.r"));
	ExpectRoughness(TEXT("ParticlePositionWS absolute"), [](UMaterial& M) -> UMaterialExpression*
	{
		UMaterialExpressionParticlePositionWS* Position = AddExpression<UMaterialExpressionParticlePositionWS>(M);
		Position->OriginType = EPositionOrigin::Absolute;
		return Position;
	}, 0, TEXT("WSDemote(WSGetX(GetParticleWorldPosition(Parameters)))"));
	ExpectRoughness(TEXT("ParticlePositionWS camera relative"), [](UMaterial& M) -> UMaterialExpression*
	{
		UMaterialExpressionParticlePositionWS* Position = AddExpression<UMaterialExpressionParticlePositionWS>(M);
		Position->OriginType = EPositionOrigin::CameraRelative;
		return Position;
	}, 0, TEXT("Parameters.Particle.TranslatedWorldPositionAndSize.xyz.r"));

	return true;
}

// The legacy translator runs the Compile of the collection and texture array expressions, which moved to translation partials.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch3CollectionTest,
	"System.Engine.Materials.Translation.Legacy.Batch3CollectionExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch3CollectionTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const TStrongObjectPtr<UMaterialParameterCollection> Collection(NewObject<UMaterialParameterCollection>(GetTransientPackage(), NAME_None, RF_Transient));
	FCollectionScalarParameter& Scalar = Collection->ScalarParameters.AddDefaulted_GetRef();
	Scalar.ParameterName = TEXT("Wetness");
	Scalar.DefaultValue = 0.5f;
	Scalar.Id = FGuid::NewGuid();
	for (int32 Row = 0; Row < 4; ++Row)
	{
		FCollectionVectorParameter& Vector = Collection->VectorParameters.AddDefaulted_GetRef();
		Vector.ParameterName = *FString::Printf(TEXT("Row%d"), Row);
		Vector.Id = FGuid::NewGuid();
	}

	const auto HasError = [](const TArray<FString>& Errors, const TCHAR* Text)
	{
		return Errors.ContainsByPredicate([Text](const FString& Error) { return Error.Contains(Text); });
	};

	// A collection parameter reads the collection uniform buffer.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionCollectionParameter* Parameter = AddExpression<UMaterialExpressionCollectionParameter>(*Material);
		Parameter->Collection = Collection.Get();
		Parameter->ParameterName = Scalar.ParameterName;
		Parameter->ParameterId = Scalar.Id;
		Material->GetEditorOnlyData()->Roughness.Connect(0, Parameter);
		const FString Source = TranslateLegacy(*this, *Material);
		// The transient collection has no uniform buffer struct, so the source does not name it: the compile succeeding is what is pinned.
		TestFalse(TEXT("A scalar collection parameter translates"), Source.IsEmpty());
	}

	// A collection parameter without a collection fails the compile.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionCollectionParameter* Parameter = AddExpression<UMaterialExpressionCollectionParameter>(*Material);
		Material->GetEditorOnlyData()->Roughness.Connect(0, Parameter);
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("A collection parameter without a collection reports it"), HasError(Errors, TEXT("CollectionParameter has invalid Collection!")));
	}

	// A collection transform needs an input and a collection.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionCollectionTransform* Transform = AddExpression<UMaterialExpressionCollectionTransform>(*Material);
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Transform, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("A collection transform without an input reports it"), HasError(Errors, TEXT("CollectionTransform missing input")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionCollectionTransform* Transform = AddExpression<UMaterialExpressionCollectionTransform>(*Material);
		Transform->Input.Connect(0, AddExpression<UMaterialExpressionConstant3Vector>(*Material));
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Transform, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("A collection transform without a collection reports it"), HasError(Errors, TEXT("CollectionTransform has invalid Collection!")));
	}

	// A collection transform of a vector reads the first row of the collection.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionCollectionTransform* Transform = AddExpression<UMaterialExpressionCollectionTransform>(*Material);
		Transform->Input.Connect(0, AddExpression<UMaterialExpressionConstant3Vector>(*Material));
		Transform->Collection = Collection.Get();
		Transform->ParameterName = TEXT("Row0");
		Transform->ParameterId = Collection->VectorParameters[0].Id;
		Transform->TransformType = EParameterCollectionTransformType::Vector;
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Transform, 0));
		const FString Source = TranslateLegacy(*this, *Material);
		TestFalse(TEXT("A collection transform translates"), Source.IsEmpty());
	}

	// The texture array samples need their coordinates.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionTextureSampleParameter2DArray* Sample = AddExpression<UMaterialExpressionTextureSampleParameter2DArray>(*Material);
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Sample, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("A 2D array sample without coordinates reports it"), HasError(Errors, TEXT("2D array sample needs UVW input")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionTextureSampleParameterCubeArray* Sample = AddExpression<UMaterialExpressionTextureSampleParameterCubeArray>(*Material);
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Sample, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("A cube array sample without coordinates reports it"), HasError(Errors, TEXT("Cube Array sample needs UV input")));
	}

	return true;
}

// The legacy translator runs the Compile of the distance field and noise expressions, which moved to translation partials. An expression
// left out of the translation, or compiled to another HLSL function, drops its code from the source.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch4DistanceNoiseTest,
	"System.Engine.Materials.Translation.Legacy.Batch4DistanceNoiseExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch4DistanceNoiseTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const auto TranslateExpression = [this](TFunctionRef<UMaterialExpression*(UMaterial&)> AddExpressionToTest)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		if (UMaterialExpression* Expression = AddExpressionToTest(*Material))
		{
			Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Expression, 0));
		}
		return TranslateLegacy(*this, *Material);
	};
	// Whether the body of the material assigns a local from a call of the function. The template names the functions too, in their
	// definitions, so only the assignments to the locals of the body count.
	const auto HasCall = [](const FString& Source, const FString& Function)
	{
		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			const FString Trimmed = Line.TrimStartAndEnd();
			if (Trimmed.StartsWith(TEXT("MaterialFloat")) && Trimmed.Contains(TEXT(" Local")) && Trimmed.Contains(TEXT(" = ")) && Trimmed.Contains(Function + TEXT("(")))
			{
				return true;
			}
		}
		return false;
	};

	const FString EmptySource = TranslateExpression([](UMaterial&) -> UMaterialExpression* { return nullptr; });
	UTEST_FALSE(TEXT("The legacy translation of the empty material produced source"), EmptySource.IsEmpty());
	UTEST_FALSE(TEXT("The empty material calls no noise"), HasCall(EmptySource, TEXT("MaterialExpressionNoise")));

	UTEST_TRUE(TEXT("Noise compiles to the noise function"), HasCall(TranslateExpression([](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionNoise* Noise = AddExpression<UMaterialExpressionNoise>(Material);
		Noise->NoiseFunction = NOISEFUNCTION_GradientALU;
		Noise->Levels = 3;
		return Noise;
	}), TEXT("MaterialExpressionNoise")));
	UTEST_TRUE(TEXT("VectorNoise compiles to the vector noise function"), HasCall(TranslateExpression([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionVectorNoise>(Material); }), TEXT("MaterialExpressionVectorNoise")));
	UTEST_TRUE(TEXT("Sobol compiles to the Sobol index"), HasCall(TranslateExpression([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSobol>(Material); }), TEXT("SobolIndex")));
	UTEST_TRUE(TEXT("TemporalSobol compiles to the Sobol index"), HasCall(TranslateExpression([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionTemporalSobol>(Material); }), TEXT("SobolIndex")));

	// A distance field expression needs a shader platform that renders distance fields.
	if (IsUsingDistanceFields(GMaxRHIShaderPlatform))
	{
		UTEST_TRUE(TEXT("DistanceToNearestSurface reads the global distance field"), HasCall(TranslateExpression([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionDistanceToNearestSurface>(Material); }), TEXT("GetDistanceToNearestSurfaceGlobal")));
		UTEST_TRUE(TEXT("DistanceFieldGradient reads the global distance field"), HasCall(TranslateExpression([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionDistanceFieldGradient>(Material); }), TEXT("GetDistanceFieldGradientGlobal")));
		UTEST_TRUE(TEXT("DistanceFieldApproxAO calculates the occlusion"), HasCall(TranslateExpression([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionDistanceFieldApproxAO>(Material); }), TEXT("CalculateDistanceFieldApproxAO")));
	}
	else
	{
		AddInfo(TEXT("The shader platform does not render distance fields, so the distance field reads are not checked."));
	}

	// The rendering switch needs both inputs, and takes the one the shader platform selects.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionDistanceFieldsRenderingSwitch* Switch = AddExpression<UMaterialExpressionDistanceFieldsRenderingSwitch>(*Material);
		UMaterialExpressionConstant* Yes = AddExpression<UMaterialExpressionConstant>(*Material);
		Yes->R = 1.0f;
		Switch->Yes.Connect(0, Yes);
		Material->GetEditorOnlyData()->Roughness.Connect(0, Switch);
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		UTEST_TRUE(TEXT("The switch without 'No' reports it"), Errors.ContainsByPredicate([](const FString& Error) { return Error.Contains(TEXT("Missing DistanceFieldsRenderingSwitch input 'No'")); }));

		UMaterialExpressionConstant* No = AddExpression<UMaterialExpressionConstant>(*Material);
		No->R = 0.25f;
		Switch->No.Connect(0, No);
		const FString Source = TranslateLegacy(*this, *Material);
		const bool bYes = IsMobilePlatform(GMaxRHIShaderPlatform) ? IsMobileDistanceFieldEnabled(GMaxRHIShaderPlatform) : IsUsingDistanceFields(GMaxRHIShaderPlatform);
		UTEST_TRUE(TEXT("The switch takes the input the shader platform selects"), Source.Contains(bYes ? TEXT("PixelMaterialInputs.Roughness = 1.00000000f;") : TEXT("PixelMaterialInputs.Roughness = 0.25000000f;")));
	}

	return true;
}

// The legacy translator runs the Compile of the hair, font and vertex attribute expressions through their FMaterialExpressionTranslation partials.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyHairFontVertexTest,
	"System.Engine.Materials.Translation.Legacy.HairFontVertexExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyHairFontVertexTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const auto HasError = [](const TArray<FString>& Errors, const TCHAR* Text)
	{
		return Errors.ContainsByPredicate([Text](const FString& Error) { return Error.Contains(Text); });
	};

	// The source of a material whose roughness reads a component of output OutputIndex of the expression.
	const auto RoughnessSource = [this](UMaterial& Material, UMaterialExpression* Expression, int32 OutputIndex)
	{
		Material.GetEditorOnlyData()->Roughness.Connect(0, AddComponent(Material, Expression, 0, OutputIndex));
		return TranslateLegacy(*this, Material);
	};

	const auto CountOf = [](const FString& Source, const TCHAR* Text)
	{
		int32 Count = 0;
		for (int32 Index = Source.Find(Text, ESearchCase::CaseSensitive); Index != INDEX_NONE; Index = Source.Find(Text, ESearchCase::CaseSensitive, ESearchDir::FromStart, Index + 1))
		{
			++Count;
		}
		return Count;
	};

	// The generated source reads some shader inputs on its own, so each expression is pinned by what it adds to a material
	// whose roughness is a constant.
	FString BaselineSource;
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddExpression<UMaterialExpressionConstant>(*Material));
		BaselineSource = TranslateLegacy(*this, *Material);
		TestFalse(TEXT("The constant roughness material translates"), BaselineSource.IsEmpty());
	}
	const auto TestAddsRead = [&](const TCHAR* What, UMaterialExpression* Expression, UMaterial& Material, const TCHAR* Text)
	{
		const FString Source = RoughnessSource(Material, Expression, 0);
		TestTrue(What, CountOf(Source, Text) > CountOf(BaselineSource, Text));
	};

	// The vertex expressions read their shader inputs.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		TestAddsRead(TEXT("Vertex color reads the vertex color"), AddExpression<UMaterialExpressionVertexColor>(*Material), *Material, TEXT("Parameters.VertexColor"));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		TestAddsRead(TEXT("Vertex normal reads the normal of the tangent basis"), AddExpression<UMaterialExpressionVertexNormalWS>(*Material), *Material, TEXT("TangentToWorld[2]"));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		TestAddsRead(TEXT("Vertex tangent reads the tangent of the tangent basis"), AddExpression<UMaterialExpressionVertexTangentWS>(*Material), *Material, TEXT("TangentToWorld[0]"));
	}

	// The hair color without inputs reads the default melanin, redness and dye color.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		TestAddsRead(TEXT("Hair color reads the color from the melanin"), AddExpression<UMaterialExpressionHairColor>(*Material), *Material, TEXT("MaterialExpressionGetHairColorFromMelanin("));
		TestTrue(TEXT("Hair color passes the default melanin, redness and dye color"), TranslateLegacy(*this, *Material).Contains(TEXT("MaterialExpressionGetHairColorFromMelanin(0.50000000f, 0.00000000f, MaterialFloat3(1.00000000f,1.00000000f,1.00000000f))")));
	}

	// Each hair attribute output reads its own hair value, in tangent and in world space; the tangent passes the space on.
	const TCHAR* const HairReads[16] =
	{
		TEXT("MaterialExpressionGetHairUV(Parameters)"), TEXT("MaterialExpressionGetHairUV(Parameters)"),
		TEXT("MaterialExpressionGetHairDimensions(Parameters)"), TEXT("MaterialExpressionGetHairDimensions(Parameters)"),
		TEXT("MaterialExpressionGetHairSeed(Parameters)"), nullptr,
		TEXT("MaterialExpressionGetHairRootUV(Parameters)"), TEXT("MaterialExpressionGetHairBaseColor(Parameters)"),
		TEXT("MaterialExpressionGetHairRoughness(Parameters)"), TEXT("MaterialExpressionGetHairDepth(Parameters)"),
		TEXT("MaterialExpressionGetHairCoverage(Parameters)"), TEXT("MaterialExpressionGetHairAuxilaryData(Parameters)"),
		TEXT("MaterialExpressionGetAtlasUVs(Parameters)"), TEXT("MaterialExpressionGetHairGroupIndex(Parameters)"),
		TEXT("MaterialExpressionGetHairAO(Parameters)"), TEXT("MaterialExpressionGetHairClumpID(Parameters)"),
	};
	for (const bool bUseTangentSpace : { true, false })
	{
		FString OutputSources[16];
		for (int32 OutputIndex = 0; OutputIndex < 16; ++OutputIndex)
		{
			const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
			UMaterialExpressionHairAttributes* Attributes = AddExpression<UMaterialExpressionHairAttributes>(*Material);
			Attributes->bUseTangentSpace = bUseTangentSpace;
			const FString Read = HairReads[OutputIndex] ? FString(HairReads[OutputIndex])
				: FString::Printf(TEXT("MaterialExpressionGetHairTangent(Parameters, %s)"), bUseTangentSpace ? TEXT("true") : TEXT("false"));
			OutputSources[OutputIndex] = RoughnessSource(*Material, Attributes, OutputIndex);
			TestTrue(*FString::Printf(TEXT("Hair attribute output %d, tangent space %d reads %s"), OutputIndex, bUseTangentSpace, *Read), CountOf(OutputSources[OutputIndex], *Read) > CountOf(BaselineSource, *Read));
		}
		// The outputs that share a hair value read different components of it.
		TestNotEqual(TEXT("U and V read different components of the hair UV"), OutputSources[0], OutputSources[1]);
		TestNotEqual(TEXT("Length and Radius read different components of the hair dimensions"), OutputSources[2], OutputSources[3]);
	}

	// Without a font, the sample and the parameter report it.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, AddExpression<UMaterialExpressionFontSample>(*Material), 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("A font sample without a font reports it"), HasError(Errors, TEXT("Missing input Font")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionFontSampleParameter* Parameter = AddExpression<UMaterialExpressionFontSampleParameter>(*Material);
		Parameter->ParameterName = TEXT("Glyphs");
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Parameter, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("A font parameter without a font falls back to the sample, which reports it"), HasError(Errors, TEXT("Missing input Font")));
	}

	// A page out of range is reported with the number of pages.
	const TStrongObjectPtr<UTexture2D> Page(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<UFont> Font(NewObject<UFont>(GetTransientPackage(), NAME_None, RF_Transient));
	Font->FontCacheType = EFontCacheType::Offline;
	Font->Textures.Add(Page.Get());
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionFontSample* Sample = AddExpression<UMaterialExpressionFontSample>(*Material);
		Sample->Font = Font.Get();
		Sample->FontTexturePage = 3;
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Sample, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("A font page out of range reports it"), HasError(Errors, TEXT("Invalid font page 3. Max allowed is 1")));
	}

	// A runtime cached font can't be sampled.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionFontSample* Sample = AddExpression<UMaterialExpressionFontSample>(*Material);
		Font->FontCacheType = EFontCacheType::Runtime;
		Sample->Font = Font.Get();
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Sample, 0));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		Font->FontCacheType = EFontCacheType::Offline;
		TestTrue(TEXT("A runtime cached font reports it"), HasError(Errors, TEXT("only offline cached fonts can be sampled")));
	}

	// A valid page is sampled, by the sample and by a named parameter.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionFontSample* Sample = AddExpression<UMaterialExpressionFontSample>(*Material);
		Sample->Font = Font.Get();
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Sample, 0));
		const FString Source = TranslateLegacy(*this, *Material);
		TestTrue(TEXT("A font sample samples its page"), CountOf(Source, TEXT("Texture2DSample")) > CountOf(BaselineSource, TEXT("Texture2DSample")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionFontSampleParameter* Parameter = AddExpression<UMaterialExpressionFontSampleParameter>(*Material);
		Parameter->ParameterName = TEXT("Glyphs");
		Parameter->Font = Font.Get();
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddComponent(*Material, Parameter, 0));
		FMaterialCompilationOutput CompilationOutput;
		const FString Source = TranslateLegacy(*this, *Material, nullptr, &CompilationOutput);
		TestTrue(TEXT("A font parameter samples its page"), CountOf(Source, TEXT("Texture2DSample")) > CountOf(BaselineSource, TEXT("Texture2DSample")));
		const FUniformExpressionSet& Uniforms = CompilationOutput.UniformExpressionSet;
		bool bNamedParameter = false;
		for (int32 Index = 0; Index < Uniforms.GetNumTextures(EMaterialTextureParameterType::Standard2D); ++Index)
		{
			bNamedParameter |= Uniforms.GetTextureParameter(EMaterialTextureParameterType::Standard2D, Index).ParameterInfo.GetName() == FName(TEXT("Glyphs"));
		}
		TestTrue(TEXT("A font parameter samples its page through a texture parameter of its name"), bNamedParameter);
	}

	return true;
}

// The legacy translator runs the Compile of the texture expressions, which live in translation partials. Each one reports
// the input it is missing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyBatch5TextureTest,
	"System.Engine.Materials.Translation.Legacy.Batch5TextureExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyBatch5TextureTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const auto ErrorsOf = [this](TFunctionRef<UMaterialExpression*(UMaterial&)> AddExpressionToTest)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpression* Expression = AddExpressionToTest(*Material);
		Material->GetEditorOnlyData()->BaseColor.Connect(0, Expression);
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		return Errors;
	};

	UTEST_TRUE(TEXT("TextureProperty without a texture reports it"), Reports(ErrorsOf([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionTextureProperty>(Material); }), TEXT("Missing input texture")));
	UTEST_TRUE(TEXT("MeshPaintTextureReplace without a default reports it"), Reports(ErrorsOf([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionMeshPaintTextureReplace>(Material); }), TEXT("Missing input Default")));
	UTEST_TRUE(TEXT("RecordTextureStreamingInfo without a texture reports it"), Reports(ErrorsOf([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionRecordTextureStreamingInfo>(Material); }), TEXT("Missing input TextureObject")));
	UTEST_TRUE(TEXT("SparseVolumeTextureSample without a texture reports it"), Reports(ErrorsOf([](UMaterial& Material) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSparseVolumeTextureSample>(Material); }), TEXT("Missing input texture")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySceneTextureExpressionsTest,
	"System.Engine.Materials.Translation.Legacy.SceneTextureExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySceneTextureExpressionsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const TStrongObjectPtr<UMaterial> Surface = NewLegacyMaterial();
	auto* DBuffer = AddExpression<UMaterialExpressionDBufferTexture>(*Surface);
	DBuffer->DBufferTextureId = DBT_C;
	Surface->GetEditorOnlyData()->EmissiveColor.Connect(1, DBuffer);
	const FString SurfaceSource = TranslateLegacy(*this, *Surface);
	TestTrue(TEXT("Reads the decal buffer"), SurfaceSource.Contains(TEXT("MaterialExpressionDBufferTextureLookup(Parameters,")));

	const TStrongObjectPtr<UMaterial> PostProcess = NewLegacyMaterial();
	PostProcess->MaterialDomain = MD_PostProcess;
	auto* Scene = AddExpression<UMaterialExpressionPathTracingBufferTexture>(*PostProcess);
	Scene->PathTracingBufferTextureId = PTBT_Normal;
	auto* Mask = AddExpression<UMaterialExpressionConstant>(*PostProcess);
	Mask->R = 0.25f;
	auto* Outline = AddExpression<UMaterialExpressionOutlineLerp>(*PostProcess);
	Outline->SceneColor.Connect(1, Scene);
	Outline->Outline.Connect(0, Mask);
	PostProcess->GetEditorOnlyData()->EmissiveColor.Connect(0, Outline);
	const FString PostProcessSource = TranslateLegacy(*this, *PostProcess);
	TestTrue(TEXT("Reads the path tracing buffer"), PostProcessSource.Contains(TEXT("MaterialExpressionPathTracingBufferTextureLookup(Parameters,")));
	for (int32 Index = 0; Index < 4; ++Index)
	{
		const FString Function = FString::Printf(TEXT("GetOutlineLerpOutput%d("), Index);
		TestTrue(*Function, PostProcessSource.Contains(Function));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySceneInputsTest,
	"System.Engine.Materials.Translation.Legacy.SceneInputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySceneInputsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	// Subtract template code from an empty material with the same domain and blend mode.
	const auto EmptySource = [this](const UMaterial& Material)
	{
		const TStrongObjectPtr<UMaterial> Empty = NewLegacyMaterial();
		Empty->MaterialDomain = Material.MaterialDomain;
		Empty->BlendMode = Material.BlendMode;
		return TranslateLegacy(*this, *Empty);
	};
	const auto AddedCalls = [](const FString& Source, const FString& Baseline, const TCHAR* Fragment)
	{
		const auto Count = [Fragment](const FString& Text)
		{
			int32 Matches = 0;
			for (int32 Pos = Text.Find(Fragment, ESearchCase::CaseSensitive); Pos != INDEX_NONE; Pos = Text.Find(Fragment, ESearchCase::CaseSensitive, ESearchDir::FromStart, Pos + 1))
			{
				++Matches;
			}
			return Matches;
		};
		return Count(Source) - Count(Baseline);
	};

	const TStrongObjectPtr<UMaterial> Translucent = NewLegacyMaterial();
	Translucent->BlendMode = BLEND_Translucent;
	const FString EmptyScene = EmptySource(*Translucent);
	const bool bSupportsSceneColor = !IsMobilePlatform(GMaxRHIShaderPlatform) || IsMobileDeferredShadingEnabled(GMaxRHIShaderPlatform);
	if (bSupportsSceneColor)
	{
		auto* Color = AddExpression<UMaterialExpressionSceneColor>(*Translucent);
		Color->InputMode = EMaterialSceneAttributeInputMode::OffsetFraction;
		Color->ConstInput = FVector2D(0.125, 0.25);
		Translucent->GetEditorOnlyData()->EmissiveColor.Connect(0, Color);
	}
	auto* Depth = AddExpression<UMaterialExpressionSceneDepth>(*Translucent);
	Depth->InputMode = EMaterialSceneAttributeInputMode::Coordinates;
	Depth->Input.Connect(0, AddExpression<UMaterialExpressionConstant2Vector>(*Translucent));
	auto* Fade = AddExpression<UMaterialExpressionDepthFade>(*Translucent);
	Fade->FadeDistance.Connect(0, Depth);
	Translucent->GetEditorOnlyData()->Opacity.Connect(0, Fade);
	const FString SceneSource = TranslateLegacy(*this, *Translucent);
	if (bSupportsSceneColor)
	{
		TestTrue(TEXT("Scene color lookup"), AddedCalls(SceneSource, EmptyScene, TEXT("DecodeSceneColorAndAlpharForMaterialNode(")) > 0);
	}
	TestTrue(TEXT("Both scene depth with coordinates and depth fade sample depth"), AddedCalls(SceneSource, EmptyScene, TEXT("CalcSceneDepth(")) >= 2);

	const TStrongObjectPtr<UMaterial> PostProcess = NewLegacyMaterial();
	PostProcess->MaterialDomain = MD_PostProcess;
	auto* Texture = AddExpression<UMaterialExpressionSceneTexture>(*PostProcess);
	Texture->SceneTextureId = PPI_PostProcessInput0;
	auto* User = AddExpression<UMaterialExpressionUserSceneTexture>(*PostProcess);
	User->UserSceneTexture = TEXT("BloomInput");
	User->bFiltered = true;
	User->bClamped = true;
	auto* Water = AddExpression<UMaterialExpressionSceneDepthWithoutWater>(*PostProcess);
	Water->InputMode = EMaterialSceneAttributeInputMode::Coordinates;
	Water->Input.Connect(2, Texture);
	User->Coordinates.Connect(1, Texture);
	auto* Sum = AddExpression<UMaterialExpressionAdd>(*PostProcess);
	Sum->A.Connect(0, User);
	Sum->B.Connect(0, Water);
	PostProcess->GetEditorOnlyData()->EmissiveColor.Connect(0, Sum);
	const FString PostSource = TranslateLegacy(*this, *PostProcess);
	const FString EmptyPost = EmptySource(*PostProcess);
	TestTrue(TEXT("Depth without water"), AddedCalls(PostSource, EmptyPost, TEXT("MaterialExpressionSceneDepthWithoutWater(")) > 0);
	TestTrue(TEXT("Scene texture dimensions"), AddedCalls(PostSource, EmptyPost, TEXT("GetSceneTextureViewSize(")) > 0);
	TestTrue(TEXT("Named texture lookup"), AddedCalls(PostSource, EmptyPost, TEXT("= SceneTextureLookup(")) > 0);

	const TStrongObjectPtr<UMaterial> Decal = NewLegacyMaterial();
	Decal->MaterialDomain = MD_DeferredDecal;
	Decal->BlendMode = BLEND_Translucent;
	auto* Mip = AddExpression<UMaterialExpressionDecalMipmapLevel>(*Decal);
	Mip->TextureSize.Connect(1, AddExpression<UMaterialExpressionDecalDerivative>(*Decal));
	Decal->GetEditorOnlyData()->Roughness.Connect(0, Mip);
	Decal->GetEditorOnlyData()->BaseColor.Connect(0, AddExpression<UMaterialExpressionDecalColor>(*Decal));
	Decal->GetEditorOnlyData()->Opacity.Connect(0, AddExpression<UMaterialExpressionDecalLifetimeOpacity>(*Decal));
	const FString DecalSource = TranslateLegacy(*this, *Decal);
	const FString EmptyDecal = EmptySource(*Decal);
	TestTrue(TEXT("Decal color"), AddedCalls(DecalSource, EmptyDecal, TEXT("DecalColor()")) > 0);
	TestTrue(TEXT("Decal lifetime opacity"), AddedCalls(DecalSource, EmptyDecal, TEXT("DecalLifetimeOpacity()")) > 0);
	TestTrue(TEXT("Decal vertical derivative"), AddedCalls(DecalSource, EmptyDecal, TEXT("ComputeDecalDDY(Parameters)")) > 0);
	TestTrue(TEXT("Decal mip level"), AddedCalls(DecalSource, EmptyDecal, TEXT("ComputeDecalMipmapLevel(Parameters,")) > 0);

	const TStrongObjectPtr<UMaterial> Particle = NewLegacyMaterial();
	Particle->BlendMode = BLEND_Translucent;
	auto* Sphere = AddExpression<UMaterialExpressionSphericalParticleOpacity>(*Particle);
	Sphere->Density.Connect(2, AddExpression<UMaterialExpressionParticleSubUVProperties>(*Particle));
	Particle->GetEditorOnlyData()->Opacity.Connect(0, Sphere);
	const FString ParticleSource = TranslateLegacy(*this, *Particle);
	TestTrue(TEXT("Spherical opacity"), AddedCalls(ParticleSource, EmptyScene, TEXT("GetSphericalParticleOpacity(Parameters,")) > 0);
	TestTrue(TEXT("SubUV blend"), AddedCalls(ParticleSource, EmptyScene, TEXT("Parameters.Particle.SubUVLerp")) > 0);
	return true;
}

// The legacy translator runs the Compile of the parameter, color ramp and Get/SetMaterialAttributes expressions, which live in
// translation partials. Catches one that isn't registered, so the expression compiles to nothing, or that reads the wrong value.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyParameterAttributeTest,
	"System.Engine.Materials.Translation.Legacy.ParameterAttributeExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyParameterAttributeTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const auto Constant = [](UMaterial& Material, float Value)
	{
		UMaterialExpressionConstant* Expression = AddExpression<UMaterialExpressionConstant>(Material);
		Expression->R = Value;
		return Expression;
	};

	// Get reads the attribute that Set set, and not the other one.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionSetMaterialAttributes* Set = AddExpression<UMaterialExpressionSetMaterialAttributes>(*Material);
		Set->ConnectInputAttribute(MP_Specular, Constant(*Material, 0.328125f));
		Set->ConnectInputAttribute(MP_Roughness, Constant(*Material, 0.421875f));
		UMaterialExpressionGetMaterialAttributes* Get = AddExpression<UMaterialExpressionGetMaterialAttributes>(*Material);
		Get->MaterialAttributes.Connect(0, Set);
		Material->GetEditorOnlyData()->Roughness.Connect(Get->CreateOrGetOutputAttribute(MP_Roughness), Get);
		const FString Source = TranslateLegacy(*this, *Material);
		TestTrue(TEXT("GetMaterialAttributes reads the roughness SetMaterialAttributes set"), Source.Contains(TEXT("0.421875")));
		TestFalse(TEXT("GetMaterialAttributes doesn't read the specular for the roughness"), Source.Contains(TEXT("0.328125")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionGetMaterialAttributes* Get = AddExpression<UMaterialExpressionGetMaterialAttributes>(*Material);
		Get->CreateOrGetOutputAttribute(MP_Roughness);
		Get->AttributeGetTypes.Add(FGuid(Get->AttributeGetTypes[0]));
		Material->GetEditorOnlyData()->Roughness.Connect(1, Get);
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("GetMaterialAttributes reports a repeated attribute"), Reports(Errors, TEXT("Duplicate attribute types.")));
	}

	// A ramp with a constant input is its curve's value: the default curve goes from white to black.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionColorRamp* Ramp = AddExpression<UMaterialExpressionColorRamp>(*Material);
		Ramp->ConstInput = 0.421875f;
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Ramp);
		TestTrue(TEXT("ColorRamp evaluates its curve"), TranslateLegacy(*this, *Material).Contains(TEXT("MaterialFloat4(0.57812500f,0.57812500f,0.57812500f,")));
	}

	// The parameters.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionDynamicParameter* Dynamic = AddExpression<UMaterialExpressionDynamicParameter>(*Material);
		Dynamic->ParameterIndex = 2;
		Material->GetEditorOnlyData()->EmissiveColor.Connect(4, Dynamic);
		UMaterialExpressionChannelMaskParameter* Mask = AddExpression<UMaterialExpressionChannelMaskParameter>(*Material);
		Mask->ParameterName = TEXT("LegacyMask");
		Mask->Input.Connect(0, AddExpression<UMaterialExpressionVertexColor>(*Material));
		Material->GetEditorOnlyData()->Roughness.Connect(0, Mask);
		UMaterialExpressionDoubleVectorParameter* Wide = AddExpression<UMaterialExpressionDoubleVectorParameter>(*Material);
		Wide->ParameterName = TEXT("LegacyWide");
		Material->GetEditorOnlyData()->BaseColor.Connect(0, Wide);

		FMaterialCompilationOutput CompilationOutput;
		const FString Source = TranslateLegacy(*this, *Material, nullptr, &CompilationOutput);
		if (!TestFalse(TEXT("The parameters translate"), Source.IsEmpty()))
		{
			return false;
		}
		const int32 CallStart = Source.Find(TEXT("GetDynamicParameter(Parameters.Particle"), ESearchCase::CaseSensitive);
		const int32 CallEnd = Source.Find(TEXT(";"), ESearchCase::CaseSensitive, ESearchDir::FromStart, CallStart);
		TestTrue(TEXT("DynamicParameter reads the particle's parameter of its index"), CallStart != INDEX_NONE && Source.Mid(CallStart, CallEnd - CallStart).Contains(TEXT(", 2)")));
		const auto HasNumericParameter = [&CompilationOutput](FName Name, EMaterialParameterType Type)
		{
			// The material has three numeric parameters: these two, and the SelectionColor that the editor adds to the emissive color.
			for (const uint32 Index : { 0u, 1u, 2u })
			{
				const FMaterialNumericParameterInfo& Parameter = CompilationOutput.UniformExpressionSet.GetNumericParameter(Index);
				if (Parameter.ParameterInfo.GetName() == Name && Parameter.ParameterType == Type)
				{
					return true;
				}
			}
			return false;
		};
		TestTrue(TEXT("ChannelMaskParameter is a vector parameter of its name"), HasNumericParameter(TEXT("LegacyMask"), EMaterialParameterType::Vector));
		TestTrue(TEXT("DoubleVectorParameter is a double vector parameter of its name"), HasNumericParameter(TEXT("LegacyWide"), EMaterialParameterType::DoubleVector));
	}

	// Only the channel mask's own Compile reports this. Without it, the mask would compile as its base class, a vector parameter.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddExpression<UMaterialExpressionChannelMaskParameter>(*Material));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("ChannelMaskParameter reports a missing input"), Reports(Errors, TEXT("Missing mask input")));
	}

	// A curve atlas row samples its atlas at the row of its curve, and reports a missing atlas and curve.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, AddExpression<UMaterialExpressionCurveAtlasRowParameter>(*Material));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("CurveAtlasRowParameter reports that it has no curve or atlas"), Reports(Errors, TEXT("The curve and atlas are not currently set.")));
	}
	{
		const TStrongObjectPtr<UCurveLinearColorAtlas> Atlas(NewObject<UCurveLinearColorAtlas>(GetTransientPackage(), NAME_None, RF_Transient));
		UCurveLinearColor* Curve = NewObject<UCurveLinearColor>(Atlas.Get());
		Atlas->GetGradientCurves() = { NewObject<UCurveLinearColor>(Atlas.Get()), Curve };
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionCurveAtlasRowParameter* Row = AddExpression<UMaterialExpressionCurveAtlasRowParameter>(*Material);
		Row->ParameterName = TEXT("LegacyRow");
		Row->Atlas = Atlas.Get();
		Row->Curve = Curve;
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Row);
		TranslateLegacy(*this, *Material);
		TestEqual(TEXT("CurveAtlasRowParameter takes the row of its curve"), Row->DefaultValue, 1.0f);
	}

	return true;
}

// The convert node compiles with the legacy translator: its mappings pick the components, a component without one gets the default,
// and a mapping of something that isn't there is reported, negative indices too.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyConvertTest,
	"System.Engine.Materials.Translation.Legacy.Convert",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyConvertTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
	UMaterialExpressionConstant3Vector* Color = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
	Color->Constant = FLinearColor(0.421875f, 0.328125f, 0.234375f);
	UMaterialExpressionConvert* Convert = AddExpression<UMaterialExpressionConvert>(*Material);
	Convert->ConvertInputs.SetNum(1);
	Convert->ConvertInputs[0].Type = EMaterialExpressionConvertType::Vector3;
	Convert->ConvertInputs[0].ExpressionInput.Connect(0, Color);
	Convert->ConvertOutputs.SetNum(1);
	Convert->ConvertOutputs[0].Type = EMaterialExpressionConvertType::Vector2;
	Convert->ConvertOutputs[0].DefaultValue = FLinearColor(0.140625f, 0.0f, 0.0f);
	Convert->ConvertMappings = { { 0, 2, 0, 1 } };
	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Convert);

	const FString Source = TranslateLegacy(*this, *Material);
	TestTrue(TEXT("The default of the first component and the mapped second one are appended"), Source.Contains(TEXT("MaterialFloat2(0.14062500f,MaterialFloat3(0.42187500f,0.32812500f,0.23437500f).rgb.b)")));

	const auto GetErrors = [this, &Material, Convert](const FMaterialExpressionConvertMapping& Mapping)
	{
		Convert->ConvertMappings = { Mapping };
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		return Errors;
	};
	TestTrue(TEXT("Too large an output component is reported"), Reports(GetErrors({ 0, 0, 0, 2 }), TEXT("Invalid Mapping Output Component Index")));
	TestTrue(TEXT("A negative output component is reported"), Reports(GetErrors({ 0, 0, 0, -1 }), TEXT("Invalid Mapping Output Component Index")));
	TestTrue(TEXT("An input that isn't there is reported"), Reports(GetErrors({ 1, 0, 0, 0 }), TEXT("Invalid Mapping Input Index")));
	TestTrue(TEXT("Too large an input component is reported"), Reports(GetErrors({ 0, 3, 0, 0 }), TEXT("Invalid Mapping Input Component Index")));
	TestTrue(TEXT("A negative input component is reported"), Reports(GetErrors({ 0, -1, 0, 0 }), TEXT("Invalid Mapping Input Component Index")));
	return true;
}

// The custom HLSL and the vertex interpolator compile with the legacy translator, and report a missing input.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacyCustomTest,
	"System.Engine.Materials.Translation.Legacy.CustomAndVertexInterpolator",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacyCustomTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	auto AddCustom = [](UMaterial& Material, const TCHAR* Code)
	{
		UMaterialExpressionCustom* Custom = AddExpression<UMaterialExpressionCustom>(Material);
		Custom->OutputType = CMOT_Float1;
		Custom->Code = Code;
		Custom->Inputs[0].InputName = TEXT("Weight");
		return Custom;
	};

	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionConstant* Weight = AddExpression<UMaterialExpressionConstant>(*Material);
		Weight->R = 0.421875f;
		UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("return Weight * 0.328125f;"));
		Custom->Inputs[0].Input.Connect(0, Weight);
		Material->GetEditorOnlyData()->Roughness.Connect(0, Custom);
		const FString Source = TranslateLegacy(*this, *Material);
		TestTrue(TEXT("The code of Custom is in the shader"), Source.Contains(TEXT("return Weight * 0.328125f;")));
		TestTrue(TEXT("The input of Custom is in the shader"), Source.Contains(TEXT("0.421875")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->GetEditorOnlyData()->Roughness.Connect(0, AddCustom(*Material, TEXT("return Weight;")));
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("Custom reports a missing input"), Reports(Errors, TEXT("Custom material Custom missing input 1 (Weight)")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("return Weight + 0.328125f;"));
		const FString Source = TranslateLegacy(*this, *Material, nullptr, nullptr, Custom);
		TestTrue(TEXT("The preview has the code of Custom"), Source.Contains(TEXT("return Weight + 0.328125f;")));
		TestTrue(TEXT("The preview of Custom reads zero for a missing input"), Source.Contains(TEXT("CustomExpression0(Parameters,0.0")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionVertexInterpolator* Interpolator = AddExpression<UMaterialExpressionVertexInterpolator>(*Material);
		Interpolator->Input.Connect(0, AddExpression<UMaterialExpressionVertexColor>(*Material));
		Material->GetEditorOnlyData()->BaseColor.Connect(0, Interpolator);
		FMaterialCompilationOutput CompilationOutput;
		TestFalse(TEXT("The vertex interpolator translates"), TranslateLegacy(*this, *Material, nullptr, &CompilationOutput).IsEmpty());
		TestEqual(TEXT("The interpolator passes three components"), (int32)CompilationOutput.NumUsedCustomInterpolatorScalars, 3);

		Interpolator->Input.Expression = nullptr;
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("VertexInterpolator reports a missing input"), Reports(Errors, TEXT("Input missing")));
	}

	return true;
}

// The SpeedTree, neural network and material cache field nodes compile with the legacy translator, with and without their inputs.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySpeedTreeNeuralCacheTest,
	"System.Engine.Materials.Translation.Legacy.SpeedTreeNeuralCacheExpressions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySpeedTreeNeuralCacheTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacyBatch3Tests;

	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionSpeedTree* SpeedTree = AddExpression<UMaterialExpressionSpeedTree>(*Material);
		SpeedTree->GeometryType = STG_Frond;
		SpeedTree->WindType = STW_Palm;
		SpeedTree->LODType = STLOD_Smooth;
		SpeedTree->BillboardThreshold = 0.625f;
		Material->GetEditorOnlyData()->WorldPositionOffset.Connect(0, SpeedTree);
		const FString Source = TranslateLegacy(*this, *Material);
		TestTrue(TEXT("SpeedTree passes its settings, without an extra bend"), Source.Contains(TEXT("GetSpeedTreeVertexOffset(Parameters, 1.00000000f, 5.00000000f, 1.00000000f, 0.625, false, false,")));

		UMaterialExpressionConstant3Vector* Bend = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
		Bend->Constant = FLinearColor(0.421875f, 0.328125f, 0.234375f);
		SpeedTree->ExtraBendWS.Connect(0, Bend);
		SpeedTree->bAccurateWindVelocities = true;
		const FString BentSource = TranslateLegacy(*this, *Material);
		TestTrue(TEXT("SpeedTree passes the connected extra bend"), BentSource.Contains(TEXT("GetSpeedTreeVertexOffset(Parameters, 1.00000000f, 5.00000000f, 1.00000000f, 0.625, false, true,")));
		TestTrue(TEXT("SpeedTree uses the previous wind for accurate velocities"), BentSource.Contains(TEXT("GetSpeedTreeVertexOffset(Parameters, 1.00000000f, 5.00000000f, 1.00000000f, 0.625, true, true,")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->MaterialDomain = MD_PostProcess;
		UMaterialExpressionNeuralNetworkOutput* Output = AddExpression<UMaterialExpressionNeuralNetworkOutput>(*Material);
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Output);
		FMaterialCompilationOutput CompilationOutput;
		TestTrue(TEXT("The neural output reads the texture"), TranslateLegacy(*this, *Material, nullptr, &CompilationOutput).Contains(TEXT("NeuralTextureOutput(Parameters,")));
		TestTrue(TEXT("The neural output marks the material"), CompilationOutput.bUsedWithNeuralNetworks);
		Output->NeuralIndexType = NIT_BufferIndex;
		TestTrue(TEXT("The neural output reads the buffer"), TranslateLegacy(*this, *Material).Contains(TEXT("NeuralBufferOutput(Parameters,")));

		UMaterialExpressionNeuralNetworkInput* Input = AddExpression<UMaterialExpressionNeuralNetworkInput>(*Material);
		UMaterialExpressionConstant3Vector* Value = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
		Value->Constant = FLinearColor(0.421875f, 0.328125f, 0.234375f);
		Input->Input0.Connect(0, Value);
		const FString Source = TranslateLegacy(*this, *Material);
		for (const TCHAR* Name : { TEXT("GetNeuralInput0("), TEXT("GetNeuralInput1("), TEXT("GetNeuralInput2("), TEXT("0.421875") })
		{
			TestTrue(FString::Printf(TEXT("The neural input writes %s"), Name), Source.Contains(Name));
		}
	}
	{
		// Only the MaterialCache node takes a field, so another input can't convert the value it got.
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionMaterialCacheFieldParameter* Field = AddExpression<UMaterialExpressionMaterialCacheFieldParameter>(*Material);
		Field->ParameterName = TEXT("Field");
		Material->GetEditorOnlyData()->Roughness.Connect(0, Field);
		TArray<FString> Errors;
		TranslateLegacy(*this, *Material, &Errors);
		TestTrue(TEXT("The field parameter compiles to a value that isn't numeric"), Reports(Errors, TEXT("Cannot force a cast between non-numeric types")));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
