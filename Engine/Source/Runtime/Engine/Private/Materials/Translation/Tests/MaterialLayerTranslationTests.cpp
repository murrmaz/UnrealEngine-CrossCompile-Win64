// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/Engine.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCollection.h"
#include "Engine/VirtualTextureCollection.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionDBufferTexture.h"
#include "Materials/MaterialExpressionDistanceCullFade.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionHairAttributes.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionMeshPaintTextureObject.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionPreviousFrameSwitch.h"
#include "Materials/MaterialExpressionReflectionVectorWS.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionScreenPosition.h"
#include "Materials/MaterialExpressionSphericalParticleOpacity.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#include "Materials/MaterialExpressionTextureCollectionParameter.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialLayerTranslation.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRUniforms.h"
#include "MIR/MIRValues.h"
#include "Misc/ScopeExit.h"
#include "RenderUtils.h"
#include "RHIShaderPlatform.h"
#include "StaticParameterSet.h"
#include "Templates/Function.h"
#include "UObject/GCObject.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"

// A layer root translated on its own with TranslateMaterialLayer: the uniform layout and the referenced textures it owns,
// its virtual texture stacks and feedback, and the parameter overrides of a function instance root.
namespace UE::MaterialLayerTranslationTests
{

using namespace UE::MaterialTranslationTests;
using MIR::FValueRef;

// The translation of a layer root at high quality for the running shader platform.
struct FMaterialLayerTest : public FGCObject
{
	FMaterialLayerTranslation Translation;
	TArray<FString> Errors;

	//~ Begin FGCObject interface
	virtual void AddReferencedObjects(FReferenceCollector& Collector) override
	{
		Collector.AddPropertyReferencesWithStructARO(FMaterialLayerTranslation::StaticStruct(), &Translation);
	}

	virtual FString GetReferencerName() const override
	{
		return TEXT("FMaterialLayerTest");
	}
	//~ End FGCObject interface

	bool Translate(UMaterialFunctionInterface& InLayerRoot)
	{
		const FTranslateMaterialLayerParams Params{
			.LayerRoot = &InLayerRoot,
			.ShaderPlatform = GMaxRHIShaderPlatform,
			.QualityLevel = EMaterialQualityLevel::High,
			.OutCompileErrors = &Errors,
		};
		return MaterialTranslation::TranslateMaterialLayer(Params, Translation);
	}

	bool TranslateOrError(FAutomationTestBase& Test, UMaterialFunctionInterface& InLayerRoot)
	{
		if (Translate(InLayerRoot))
		{
			return true;
		}
		Test.AddError(FString::Printf(TEXT("Layer translation failed: %s"), *FString::Join(Errors, TEXT(" | "))));
		return false;
	}

	bool HasError(const TCHAR* Text) const
	{
		return Errors.ContainsByPredicate([Text](FString const& Error)
		{
			return Error.Contains(Text, ESearchCase::CaseSensitive);
		});
	}
};

static TStrongObjectPtr<UMaterialFunction> NewLayerFunction()
{
	TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);
	return Function;
}

// Adds the output of the layer function, fed by the given expression.
static void AddLayerOutput(UMaterialFunction& InOutFunction, UMaterialExpression* InResult)
{
	UMaterialExpressionFunctionOutput* Output = AddExpression<UMaterialExpressionFunctionOutput>(InOutFunction);
	Output->OutputName = TEXT("Result");
	Output->A.Connect(0, InResult);
	Output->ConditionallyGenerateId(true);
}

static UMaterialExpressionTextureSampleParameter2D* AddTextureParameter(UMaterialFunction& InOutFunction, FName InName, UTexture* InTexture)
{
	UMaterialExpressionTextureSampleParameter2D* Parameter = AddExpression<UMaterialExpressionTextureSampleParameter2D>(InOutFunction);
	Parameter->ParameterName = InName;
	Parameter->Texture = InTexture;
	Parameter->AutoSetSampleType();
	return Parameter;
}

// Builds the layer of the UniformLayout test: a scalar parameter "Roughness" scaled by a constant (a preshader), a vector
// parameter "Tint" and a texture parameter "Albedo" sampling the default texture.
static void BuildUniformLayoutLayer(UMaterialFunction& InOutFunction)
{
	UMaterialExpressionScalarParameter* Roughness = AddExpression<UMaterialExpressionScalarParameter>(InOutFunction);
	Roughness->ParameterName = TEXT("Roughness");
	Roughness->DefaultValue = 0.25f;

	UMaterialExpressionConstant* Two = AddExpression<UMaterialExpressionConstant>(InOutFunction);
	Two->R = 2.0f;

	// Folds into a preshader.
	UMaterialExpressionMultiply* ScaledRoughness = AddExpression<UMaterialExpressionMultiply>(InOutFunction);
	ScaledRoughness->A.Connect(0, Roughness);
	ScaledRoughness->B.Connect(0, Two);

	UMaterialExpressionVectorParameter* Tint = AddExpression<UMaterialExpressionVectorParameter>(InOutFunction);
	Tint->ParameterName = TEXT("Tint");
	Tint->DefaultValue = FLinearColor(1.0f, 0.5f, 0.25f, 1.0f);

	UMaterialExpressionTextureSampleParameter2D* Albedo = AddTextureParameter(InOutFunction, TEXT("Albedo"), GEngine->DefaultTexture);

	UMaterialExpressionMultiply* TintedAlbedo = AddExpression<UMaterialExpressionMultiply>(InOutFunction);
	TintedAlbedo->A.Connect(0, Albedo);
	TintedAlbedo->B.Connect(0, Tint);

	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(InOutFunction);
	Make->BaseColor.Connect(0, TintedAlbedo);
	Make->Roughness.Connect(0, ScaledRoughness);
	AddLayerOutput(InOutFunction, Make);
}

// Returns whether two tables give the same parameters the same place in the uniform buffer.
static bool HaveSameLayout(FMaterialUniformTable const& InA, FMaterialUniformTable const& InB)
{
	if (InA.NumPrimitiveFloat4s != InB.NumPrimitiveFloat4s || InA.NumericParameters != InB.NumericParameters || InA.NumericParameterSlots.Num() != InB.NumericParameterSlots.Num())
	{
		return false;
	}
	for (int32 SlotIndex = 0; SlotIndex < InA.NumericParameterSlots.Num(); ++SlotIndex)
	{
		FMaterialUniformParameterEvaluation const& A = InA.NumericParameterSlots[SlotIndex];
		FMaterialUniformParameterEvaluation const& B = InB.NumericParameterSlots[SlotIndex];
		if (A.ParameterIndex != B.ParameterIndex || A.BufferOffset != B.BufferOffset || A.ComponentCount != B.ComponentCount)
		{
			return false;
		}
	}
	for (uint32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
	{
		if (InA.TextureParameters[TypeIndex] != InB.TextureParameters[TypeIndex])
		{
			return false;
		}
	}
	return InA.PreshaderData == InB.PreshaderData;
}

// The error texts of the layer read check.
static TCHAR const* const DisabledReadError = TEXT("cannot use this expression");
static TCHAR const* const CustomHLSLError = TEXT("cannot run custom HLSL code");
static TCHAR const* const VertexInterpolatorError = TEXT("cannot use vertex interpolators");
static TCHAR const* const PixelNormalError = TEXT("cannot read the pixel normal");

// Translates a layer whose emissive color is output 0 of a TExpression, configured by InConfigure. Returns whether the
// layer translates.
template<typename TExpression, typename TConfigure>
static bool TranslateReadLayer(FMaterialLayerTest& InOutTest, TConfigure InConfigure)
{
	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
	TExpression* Read = AddExpression<TExpression>(*Function);
	InConfigure(*Function, *Read);

	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->EmissiveColor.Connect(0, Read);
	AddLayerOutput(*Function, Make);
	return InOutTest.Translate(*Function);
}

template<typename TExpression>
static bool TranslateReadLayer(FMaterialLayerTest& InOutTest)
{
	return TranslateReadLayer<TExpression>(InOutTest, [](UMaterialFunction&, TExpression&) {});
}

static void AddReadInfo(FAutomationTestBase& InOutTest, TCHAR const* InRow, FMaterialLayerTest const& InTest, const bool bInTranslated)
{
	InOutTest.AddInfo(FString::Printf(TEXT("Reads row '%s': %s, errors: %s"), InRow, bInTranslated ? TEXT("translated") : TEXT("failed"), *FString::Join(InTest.Errors, TEXT(" | "))));
}

// Checks that the layer read check rejected the layer of InTest with an error containing InExpectedError.
static void ExpectReadRejected(FAutomationTestBase& InOutTest, TCHAR const* InRow, FMaterialLayerTest const& InTest, const bool bInTranslated, TCHAR const* InExpectedError)
{
	AddReadInfo(InOutTest, InRow, InTest, bInTranslated);
	InOutTest.TestFalse(FString::Printf(TEXT("%s: the layer fails to translate"), InRow), bInTranslated);
	InOutTest.TestTrue(FString::Printf(TEXT("%s: the read is reported"), InRow), InTest.HasError(InExpectedError));
}

// Checks that the layer read check accepted the layer of InTest.
static void ExpectReadAccepted(FAutomationTestBase& InOutTest, TCHAR const* InRow, FMaterialLayerTest const& InTest, const bool bInTranslated)
{
	AddReadInfo(InOutTest, InRow, InTest, bInTranslated);
	InOutTest.TestTrue(FString::Printf(TEXT("%s: the layer translates"), InRow), bInTranslated);
	InOutTest.TestFalse(FString::Printf(TEXT("%s: no disabled read is reported"), InRow), InTest.HasError(DisabledReadError));
	InOutTest.TestFalse(FString::Printf(TEXT("%s: no custom HLSL is reported"), InRow), InTest.HasError(CustomHLSLError));
	InOutTest.TestFalse(FString::Printf(TEXT("%s: no vertex interpolator is reported"), InRow), InTest.HasError(VertexInterpolatorError));
	InOutTest.TestFalse(FString::Printf(TEXT("%s: no pixel normal read is reported"), InRow), InTest.HasError(PixelNormalError));
}


static constexpr EShaderPlatform LayerTestShaderPlatform = SP_PCD3D_SM6;

// Emits a float4 value of the root or of the body of the layer function.
using FLayerTestBuildFunction = TFunction<MIR::FValueRef(FMaterialEmitter&)>;

// Adds a test output that builds the material layer "float4 L(int Buffer)", the compute graph function returning what
// InBuildBody emits, and outputs L(0) from the compute stage only.
static void BuildMaterialWithLayer(UMaterial& InOutMaterial, FLayerTestBuildFunction InBuildBody)
{
	FTranslationTestHarness::AddTestOutput(InOutMaterial, [InBuildBody = MoveTemp(InBuildBody)](FMaterialEmitter& Em)
	{
		const MIR::FType Float4 = MIR::FType::MakeFloatVector(4);

		MIR::FFunction* Function = MaterialTranslation::BeginMaterialLayer(Em, TEXTVIEW("L"), Float4);
		if (!Function)
		{
			return;
		}
		(void)MaterialTranslation::EndMaterialLayer(Em, Function, InBuildBody(Em));

		// A body is called only from the stage it is built for, so only the compute stage value calls it.
		const MIR::FValueRef Zero = Em.ConstantZero(Float4);
		const MIR::FValueRef Outputs[] = { Em.StageSwitch(Float4, Zero, Zero, Em.Call(Function, { Em.ConstantInt(0) })) };
		Em.SetCustomOutputs(TEXTVIEW("LayerTestOutput"), Outputs, EMaterialOutputFrequency::PerPixel);
	});
}

// Translates the material and lowers it to HLSL. OutFunctions is the custom_functions shader parameter, which holds
// the graph functions.
static bool TranslateMaterialWithLayer(FAutomationTestBase& InOutTest, FTranslation& OutTranslation, UMaterial& InMaterial, FString& OutFunctions)
{
	if (!OutTranslation.TranslateOrError(InOutTest, InMaterial))
	{
		return false;
	}

	(void)OutTranslation.TranslateToHLSL();
	FString const* Functions = OutTranslation.ShaderParameters.Find(TEXT("custom_functions"));
	if (!Functions)
	{
		InOutTest.AddError(TEXT("No custom_functions shader parameter was generated."));
		return false;
	}
	OutFunctions = *Functions;
	return true;
}

} // namespace UE::MaterialLayerTranslationTests

// A layer with a scalar, a vector and a texture parameter and a preshader translates to a uniform layout holding them,
// whose texture index points into referenced textures only the layer's texture is in. Translating it again gives the
// same layout.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationUniformLayoutTest, "System.Engine.Materials.LayerTranslation.UniformLayout", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationUniformLayoutTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
	BuildUniformLayoutLayer(*Function);

	FMaterialLayerTest Test;
	UTEST_TRUE(TEXT("The layer translates"), Test.TranslateOrError(*this, *Function));

	FMaterialLayerUniformLayout const& Layout = Test.Translation.UniformLayout;
	UTEST_TRUE(TEXT("The scalar parameter is the layer's"), FTranslationTestHarness::HasNumericParameter(Layout.UniformTable, EMaterialParameterType::Scalar, TEXT("Roughness")));
	UTEST_TRUE(TEXT("The vector parameter is the layer's"), FTranslationTestHarness::HasNumericParameter(Layout.UniformTable, EMaterialParameterType::Vector, TEXT("Tint")));
	UTEST_TRUE(TEXT("The scaled roughness is a preshader"), Layout.UniformTable.PreshaderData.Num() > 0);
	// The texture parameter takes no primitive value of the uniform buffer, the scalar and vector parameters and the preshader do.
	UTEST_TRUE(TEXT("The numeric parameters and the preshader are in the uniform buffer"), Layout.UniformTable.NumPrimitiveFloat4s > 0u);
	UTEST_EQUAL(TEXT("One 2D texture parameter"), Layout.UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::Standard2D].Num(), 1);

	FMaterialTextureParameterInfo const& TextureParameter = Layout.UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::Standard2D][0];
	UTEST_EQUAL(TEXT("The texture parameter is the layer's"), TextureParameter.ParameterInfo.GetName(), FName(TEXT("Albedo")));
	UTEST_EQUAL(TEXT("The texture parameter indexes the first referenced texture"), TextureParameter.TextureIndex, 0);
	UTEST_EQUAL(TEXT("The layer references one texture"), Layout.ReferencedTextures.Textures.Num(), 1);
	UTEST_TRUE(TEXT("The referenced texture is the layer's"), Layout.ReferencedTextures.Textures[0] == GEngine->DefaultTexture);

	FMaterialLayerTest SecondTest;
	UTEST_TRUE(TEXT("The layer translates again"), SecondTest.TranslateOrError(*this, *Function));
	UTEST_TRUE(TEXT("The uniform layout is the same"), HaveSameLayout(SecondTest.Translation.UniformLayout.UniformTable, Layout.UniformTable));
	UTEST_TRUE(TEXT("The referenced textures are the same"), SecondTest.Translation.UniformLayout.ReferencedTextures.Textures == Layout.ReferencedTextures.Textures);

	return true;
}

// The parameter overrides of a function instance used as the layer root apply to the graph: a static switch it
// overrides selects another branch, so another texture is referenced.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationInstanceOverrideTest, "System.Engine.Materials.LayerTranslation.InstanceOverride", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationInstanceOverrideTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	UTexture* const DefaultBranchTexture = GEngine->DefaultTexture;
	UTexture* const OverrideBranchTexture = GEngine->DefaultDiffuseTexture;
	UTEST_TRUE(TEXT("Two distinct test textures"), DefaultBranchTexture && OverrideBranchTexture && DefaultBranchTexture != OverrideBranchTexture);

	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();

	UMaterialExpressionStaticSwitchParameter* Switch = AddExpression<UMaterialExpressionStaticSwitchParameter>(*Function);
	Switch->ParameterName = TEXT("UseOverrideBranch");
	Switch->DefaultValue = false;
	Switch->A.Connect(0, AddTextureParameter(*Function, TEXT("OverrideBranch"), OverrideBranchTexture));
	Switch->B.Connect(0, AddTextureParameter(*Function, TEXT("DefaultBranch"), DefaultBranchTexture));

	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->BaseColor.Connect(0, Switch);
	AddLayerOutput(*Function, Make);

	FMaterialLayerTest BaseTest;
	UTEST_TRUE(TEXT("The base function translates"), BaseTest.TranslateOrError(*this, *Function));
	UTEST_EQUAL(TEXT("The base function references one texture"), BaseTest.Translation.UniformLayout.ReferencedTextures.Textures.Num(), 1);
	UTEST_TRUE(TEXT("The base function references the default branch texture"), BaseTest.Translation.UniformLayout.ReferencedTextures.Textures[0] == DefaultBranchTexture);

	const TStrongObjectPtr<UMaterialFunctionInstance> Instance(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
	Instance->SetParent(Function.Get());
	FStaticSwitchParameter SwitchOverride;
	SwitchOverride.ParameterInfo.Name = TEXT("UseOverrideBranch");
	SwitchOverride.Value = true;
	SwitchOverride.bOverride = true;
	Instance->StaticSwitchParameterValues.Add(SwitchOverride);

	FMaterialLayerTest InstanceTest;
	UTEST_TRUE(TEXT("The function instance translates"), InstanceTest.TranslateOrError(*this, *Instance));
	UTEST_EQUAL(TEXT("The function instance references one texture"), InstanceTest.Translation.UniformLayout.ReferencedTextures.Textures.Num(), 1);
	UTEST_TRUE(TEXT("The function instance references the override branch texture"), InstanceTest.Translation.UniformLayout.ReferencedTextures.Textures[0] == OverrideBranchTexture);

	return true;
}

// A layer using a vertex interpolator is rejected, a layer is only evaluated in the compute stage.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationVertexInterpolatorTest, "System.Engine.Materials.LayerTranslation.VertexInterpolator", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationVertexInterpolatorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
	UMaterialExpressionVertexInterpolator* Interpolator = AddExpression<UMaterialExpressionVertexInterpolator>(*Function);
	Interpolator->Input.Connect(0, AddExpression<UMaterialExpressionTextureCoordinate>(*Function));
	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->EmissiveColor.Connect(0, Interpolator);
	AddLayerOutput(*Function, Make);

	FMaterialLayerTest Test;
	UTEST_FALSE(TEXT("A layer using a vertex interpolator fails to translate"), Test.Translate(*Function));
	AddInfo(FString::Printf(TEXT("Vertex interpolator errors: %s"), *FString::Join(Test.Errors, TEXT(" | "))));
	UTEST_TRUE(TEXT("The vertex interpolator is reported"), Test.HasError(TEXT("A layer cannot use vertex interpolators")));

	return true;
}

// A layer reading a material parameter collection translates, and its uniform layout holds no parameter collection: the
// material the layer ends up in binds the collections.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationParameterCollectionTest, "System.Engine.Materials.LayerTranslation.ParameterCollection", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationParameterCollectionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	const TStrongObjectPtr<UMaterialParameterCollection> Collection(NewObject<UMaterialParameterCollection>(GetTransientPackage(), NAME_None, RF_Transient));
	FCollectionScalarParameter& Wetness = Collection->ScalarParameters.AddDefaulted_GetRef();
	Wetness.ParameterName = TEXT("Wetness");
	Wetness.DefaultValue = 0.5f;

	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
	UMaterialExpressionCollectionParameter* CollectionParameter = AddExpression<UMaterialExpressionCollectionParameter>(*Function);
	CollectionParameter->Collection = Collection.Get();
	CollectionParameter->ParameterName = Wetness.ParameterName;
	CollectionParameter->ParameterId = Wetness.Id;

	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->Roughness.Connect(0, CollectionParameter);
	AddLayerOutput(*Function, Make);

	FMaterialLayerTest Test;
	UTEST_TRUE(TEXT("The layer translates"), Test.TranslateOrError(*this, *Function));

	UTEST_EQUAL(TEXT("parameter collections are not in a layer layout"), Test.Translation.UniformLayout.UniformTable.ParameterCollections.Num(), 0);

	return true;
}

// A layer sampling a virtual texture has the virtual texture stack in its layout, and counts the feedback request of
// the sample, which runs in the compute stage body of the layer.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationVirtualTextureTest, "System.Engine.Materials.LayerTranslation.VirtualTexture", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationVirtualTextureTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	// A project without virtual texturing has nothing to test here.
	if (!UseVirtualTexturing(GMaxRHIShaderPlatform))
	{
		AddInfo(TEXT("Skipped, virtual texturing is disabled."));
		return true;
	}

	const TStrongObjectPtr<UTexture2D> Texture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
	Texture->VirtualTextureStreaming = true;

	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
	UMaterialExpressionTextureSampleParameter2D* Albedo = AddTextureParameter(*Function, TEXT("VirtualAlbedo"), Texture.Get());
	Albedo->SamplerType = SAMPLERTYPE_VirtualColor;

	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->BaseColor.Connect(0, Albedo);
	AddLayerOutput(*Function, Make);

	FMaterialLayerTest Test;
	UTEST_TRUE(TEXT("The layer translates"), Test.TranslateOrError(*this, *Function));

	FMaterialLayerUniformLayout const& Layout = Test.Translation.UniformLayout;
	UTEST_EQUAL(TEXT("One virtual texture stack"), Layout.UniformTable.VTStacks.Num(), 1);
	UTEST_EQUAL(TEXT("One virtual texture feedback request"), Layout.NumVirtualTextureFeedbackRequests, 1);

	return true;
}

// A layer reading a texture collection has one collection parameter in its layout, and the collection in its
// referenced textures.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationTextureCollectionTest, "System.Engine.Materials.LayerTranslation.TextureCollection", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationTextureCollectionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	const TStrongObjectPtr<UTextureCollection> Collection(NewObject<UTextureCollection>(GetTransientPackage(), NAME_None, RF_Transient));

	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
	UMaterialExpressionTextureCollectionParameter* CollectionParameter = AddExpression<UMaterialExpressionTextureCollectionParameter>(*Function);
	CollectionParameter->ParameterName = TEXT("Collection");
	CollectionParameter->TextureCollection = Collection.Get();

	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->Metallic.Connect(1, CollectionParameter);
	AddLayerOutput(*Function, Make);

	FMaterialLayerTest Test;
	UTEST_TRUE(TEXT("The layer translates"), Test.TranslateOrError(*this, *Function));

	FMaterialLayerUniformLayout const& Layout = Test.Translation.UniformLayout;
	UTEST_EQUAL(TEXT("One collection parameter in the layout"), Layout.UniformTable.TextureCollectionParameters.Num(), 1);
	UTEST_EQUAL(TEXT("The layer references one texture collection"), Layout.ReferencedTextures.TextureCollections.Num(), 1);
	UTEST_TRUE(TEXT("The referenced texture collection is the layer's"), Layout.ReferencedTextures.TextureCollections[0] == Collection.Get());

	return true;
}

// A layer root whose output is not a MaterialAttributes value is rejected.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationInvalidRootTest, "System.Engine.Materials.LayerTranslation.InvalidRoot", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationInvalidRootTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();

	UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(*Function);
	Constant->R = 1.0f;
	AddLayerOutput(*Function, Constant);

	FMaterialLayerTest Test;
	UTEST_FALSE(TEXT("The translation fails"), Test.Translate(*Function));
	UTEST_TRUE(TEXT("The output type is reported"), Test.HasError(TEXT("is not a MaterialAttributes value")));

	return true;
}

// With Substrate enabled, a layer's MaterialAttributes value holds the Substrate data, so without a Substrate translator
// the layer translation reports that Substrate is not available instead of building the attributes without it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationNoSubstrateTranslatorTest, "System.Engine.Materials.LayerTranslation.NoSubstrateTranslator", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationNoSubstrateTranslatorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	// The MaterialAttributes layout is built from r.Substrate once per process, so the setting is not changed here.
	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	// Swapped on the game thread for the length of this synchronous translation.
	const MaterialTranslation::ISubstrateTranslator* const EngineTranslator = &MaterialTranslation::GetSubstrateTranslator();
	MaterialTranslation::SetSubstrateTranslator(nullptr);
	ON_SCOPE_EXIT { MaterialTranslation::SetSubstrateTranslator(EngineTranslator); };

	const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
	AddLayerOutput(*Function, AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function));

	FMaterialLayerTest Test;
	UTEST_FALSE(TEXT("The translation fails"), Test.Translate(*Function));
	UTEST_TRUE(TEXT("The missing translator is reported"), Test.HasError(TEXT("Substrate is not available: no Substrate translator is installed.")));

	return true;
}

// Without a texture kind translator, as in a process without Engine, a layer sampling a virtual texture, reading a virtual
// texture collection or reading a material cache field parameter, and a material emitting the mesh paint texture
// declaration, report that virtual textures and material caches are not available. Regular textures still translate.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationNoTextureKindTranslatorTest, "System.Engine.Materials.LayerTranslation.NoTextureKindTranslator", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationNoTextureKindTranslatorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	const TCHAR* const UnavailableError = TEXT("Virtual textures and material caches are not available: no texture kind translator is installed.");

	// Swapped on the game thread for the length of these synchronous translations. A translation on another thread at the
	// same time would see the default translator too.
	const MaterialTranslation::ITextureKindTranslator* const EngineTranslator = &MaterialTranslation::GetTextureKindTranslator();
	MaterialTranslation::SetTextureKindTranslator(nullptr);
	ON_SCOPE_EXIT { MaterialTranslation::SetTextureKindTranslator(EngineTranslator); };

	// A regular texture needs no texture kind translator: a layer sampling one translates, and so does the size of one.
	{
		const TStrongObjectPtr<UTexture2D> Texture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));

		const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
		UMaterialExpressionTextureSampleParameter2D* Albedo = AddTextureParameter(*Function, TEXT("Albedo"), Texture.Get());
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
		Make->BaseColor.Connect(0, Albedo);
		AddLayerOutput(*Function, Make);

		FMaterialLayerTest Test;
		UTEST_TRUE(TEXT("The regular texture layer translates"), Test.TranslateOrError(*this, *Function));

		TStrongObjectPtr<UMaterial> Material = UE::MaterialTranslationTests::NewTestMaterial(EMaterialTranslatorProfile::Standard);
		UTexture2D* const TexturePtr = Texture.Get();
		UE::MaterialTranslationTests::FTranslationTestHarness::AddTestOutput(*Material, [TexturePtr](FMaterialEmitter& Em)
		{
			const MIR::FValueRef Size = Em.TextureSize(Em.TextureUniform(TEXT("Sized"), TexturePtr, SAMPLERTYPE_Color));
			(void)Size;
		});
		UE::MaterialTranslationTests::FTranslation Translation{ LayerTestShaderPlatform };
		UTEST_TRUE(TEXT("The size of a regular texture translates"), Translation.TranslateOrError(*this, *Material));
	}

	// Only a virtual texture is handed to the texture kind translator; other textures are regular MIR textures.
	if (UseVirtualTexturing(GMaxRHIShaderPlatform))
	{
		const TStrongObjectPtr<UTexture2D> Texture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
		Texture->VirtualTextureStreaming = true;

		const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
		UMaterialExpressionTextureSampleParameter2D* Albedo = AddTextureParameter(*Function, TEXT("VirtualAlbedo"), Texture.Get());
		Albedo->SamplerType = SAMPLERTYPE_VirtualColor;
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
		Make->BaseColor.Connect(0, Albedo);
		AddLayerOutput(*Function, Make);

		FMaterialLayerTest Test;
		UTEST_FALSE(TEXT("The virtual texture layer fails"), Test.Translate(*Function));
		UTEST_TRUE(TEXT("The virtual texture reports the missing translator"), Test.HasError(UnavailableError));
	}
	else
	{
		AddInfo(TEXT("Virtual texture case skipped, virtual texturing is disabled."));
	}

	// Only a virtual texture collection is handed to the texture kind translator; other collections are regular MIR ones.
	if (UseVirtualTexturing(GMaxRHIShaderPlatform))
	{
		const TStrongObjectPtr<UVirtualTextureCollection> Collection(NewObject<UVirtualTextureCollection>(GetTransientPackage(), NAME_None, RF_Transient));

		const TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();
		UMaterialExpressionTextureCollectionParameter* CollectionParameter = AddExpression<UMaterialExpressionTextureCollectionParameter>(*Function);
		CollectionParameter->ParameterName = TEXT("Collection");
		CollectionParameter->TextureCollection = Collection.Get();
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
		Make->Metallic.Connect(1, CollectionParameter);
		AddLayerOutput(*Function, Make);

		FMaterialLayerTest Test;
		UTEST_FALSE(TEXT("The virtual texture collection layer fails"), Test.Translate(*Function));
		UTEST_TRUE(TEXT("The virtual texture collection reports the missing translator"), Test.HasError(UnavailableError));
	}
	else
	{
		AddInfo(TEXT("Virtual texture collection case skipped, virtual texturing is disabled."));
	}

	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionMaterialCacheFieldParameter>(Test, [](UMaterialFunction&, UMaterialExpressionMaterialCacheFieldParameter& InOutRead)
		{
			InOutRead.ParameterName = TEXT("Field");
		});
		UTEST_FALSE(TEXT("The material cache field layer fails"), bTranslated);
		UTEST_TRUE(TEXT("The material cache field parameter reports the missing translator"), Test.HasError(UnavailableError));
	}

	// Only a material declaration of the mesh paint texture type reaches the translator. No material expression names one,
	// so the test output expression emits it.
	{
		TStrongObjectPtr<UMaterial> Material = UE::MaterialTranslationTests::NewTestMaterial(EMaterialTranslatorProfile::Standard);
		UE::MaterialTranslationTests::FTranslationTestHarness::AddTestOutput(*Material, [](FMaterialEmitter& Em)
		{
			// The error is reported when the declaration is emitted, so the value is not used.
			const MIR::FValueRef Descriptor = Em.Builtin(TEXT("MeshPaintTextureDescriptor"));
			(void)Descriptor;
		});

		UE::MaterialTranslationTests::FTranslation Translation{ LayerTestShaderPlatform };
		UTEST_FALSE(TEXT("The mesh paint material fails"), Translation.Translate(*Material));
		UTEST_TRUE(TEXT("The mesh paint texture reports the missing translator"), Translation.HasError(UnavailableError));
	}

	return true;
}

// A translation reported through the reflection of FMaterialLayerTranslation keeps the textures of the layer alive once
// the layer root is gone, and stops doing so once it is released.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationReferencedTexturesGCTest, "System.Engine.Materials.LayerTranslation.ReferencedTexturesGC", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationReferencedTexturesGCTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	TStrongObjectPtr<UMaterialFunction> Function = NewLayerFunction();

	// Only the layer function references the texture.
	TWeakObjectPtr<UTexture2D> Texture = UTexture2D::CreateTransient(4, 4);
	UTEST_TRUE(TEXT("The transient texture is created"), Texture.IsValid());

	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->BaseColor.Connect(0, AddTextureParameter(*Function, TEXT("Albedo"), Texture.Get()));
	AddLayerOutput(*Function, Make);

	TUniquePtr<FMaterialLayerTest> Test = MakeUnique<FMaterialLayerTest>();
	UTEST_TRUE(TEXT("The layer translates"), Test->TranslateOrError(*this, *Function));
	UTEST_EQUAL(TEXT("The layer references one texture"), Test->Translation.UniformLayout.ReferencedTextures.Textures.Num(), 1);

	Function.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	UTEST_TRUE(TEXT("The reported translation keeps the texture alive"), Texture.IsValid());

	Test.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	UTEST_FALSE(TEXT("The texture is collected once the translation is released"), Texture.IsValid());

	return true;
}

// A layer cannot use what a palette stacking several layers cannot compose, run custom HLSL code, use a vertex
// interpolator or read the pixel normal. A read only some passes provide is accepted. One layer per read.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationReadsTest, "System.Engine.Materials.LayerTranslation.Reads", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationReadsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionDBufferTexture>(Test);
		ExpectReadAccepted(*this, TEXT("DBuffer texture lookup"), Test, bTranslated);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionPreviousFrameSwitch>(Test, [](UMaterialFunction& InOutFunction, UMaterialExpressionPreviousFrameSwitch& InOutRead)
		{
			UMaterialExpressionConstant* const CurrentFrame = AddExpression<UMaterialExpressionConstant>(InOutFunction);
			CurrentFrame->R = 1.0f;
			UMaterialExpressionConstant* const PreviousFrame = AddExpression<UMaterialExpressionConstant>(InOutFunction);
			PreviousFrame->R = 0.5f;
			InOutRead.CurrentFrame.Connect(0, CurrentFrame);
			InOutRead.PreviousFrame.Connect(0, PreviousFrame);
		});
		ExpectReadRejected(*this, TEXT("PreviousFrameSwitch"), Test, bTranslated, DisabledReadError);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionHairAttributes>(Test);
		ExpectReadAccepted(*this, TEXT("HairAttributes"), Test, bTranslated);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionSphericalParticleOpacity>(Test);
		ExpectReadAccepted(*this, TEXT("SphericalParticleOpacity"), Test, bTranslated);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionCustom>(Test, [](UMaterialFunction&, UMaterialExpressionCustom& InOutRead)
		{
			InOutRead.Inputs.Empty();
			InOutRead.Code = TEXT("return 1.0f;");
			InOutRead.OutputType = CMOT_Float1;
		});
		ExpectReadRejected(*this, TEXT("Custom expression"), Test, bTranslated, CustomHLSLError);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionVertexInterpolator>(Test, [](UMaterialFunction& InOutFunction, UMaterialExpressionVertexInterpolator& InOutRead)
		{
			InOutRead.Input.Connect(0, AddExpression<UMaterialExpressionTextureCoordinate>(InOutFunction));
		});
		ExpectReadRejected(*this, TEXT("VertexInterpolator"), Test, bTranslated, VertexInterpolatorError);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionWorldPosition>(Test);
		ExpectReadAccepted(*this, TEXT("WorldPosition"), Test, bTranslated);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionPixelNormalWS>(Test);
		ExpectReadRejected(*this, TEXT("PixelNormalWS"), Test, bTranslated, PixelNormalError);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionReflectionVectorWS>(Test);
		ExpectReadRejected(*this, TEXT("ReflectionVectorWS"), Test, bTranslated, DisabledReadError);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionTextureSample>(Test, [](UMaterialFunction& InOutFunction, UMaterialExpressionTextureSample& InOutRead)
		{
			InOutRead.TextureObject.Connect(0, AddExpression<UMaterialExpressionMeshPaintTextureObject>(InOutFunction));
		});
		ExpectReadAccepted(*this, TEXT("Mesh paint texture"), Test, bTranslated);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionDistanceCullFade>(Test);
		ExpectReadAccepted(*this, TEXT("DistanceCullFade"), Test, bTranslated);
	}
	{
		FMaterialLayerTest Test;
		const bool bTranslated = TranslateReadLayer<UMaterialExpressionScreenPosition>(Test);
		ExpectReadAccepted(*this, TEXT("ScreenPosition"), Test, bTranslated);
	}

	return true;
}

// The table data of a layer prints its reads as dynamic layer accessor calls on the Buffer parameter of the graph function they are in.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationLoweringTest, "System.Engine.Materials.LayerTranslation.Lowering", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationLoweringTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	// The body reads a float4 parameter, a double3 parameter, a bool the preshader computes from a parameter, a half
	// marked parameter and a 2D texture parameter.
	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildMaterialWithLayer(*Material, [](FMaterialEmitter& Em)
	{
		const FValueRef UV = Em.TexCoord(0);
		const FValueRef U = Em.Subscript(UV, 0);
		const FValueRef V = Em.Subscript(UV, 1);

		const FValueRef Tint = Em.NamedPrimitiveUniform(TEXT("LayerTint"), Em.ConstantFloat4(FVector4f(1.0f, 0.5f, 0.25f, 1.0f)));
		const FValueRef Origin = Em.Swizzle(Em.NamedPrimitiveUniform(TEXT("LayerOrigin"), Em.ConstantDouble4(FVector4d(1.0e6, 2.0, 3.0, 4.0))), MIR::FSwizzleMask::XYZ());
		const FValueRef Gain = Em.NamedPrimitiveUniform(TEXT("LayerGain"), Em.ConstantFloat(1.0f));
		const FValueRef Half = Em.NamedPrimitiveUniform(TEXT("LayerHalf"), Em.ConstantFloat(0.25f));
		if (Half.IsValid())
		{
			Half->PrecisionFlags |= MIR::EPrecisionFlags::HalfRequested;
		}
		const FValueRef Albedo = Em.TextureUniform(TEXT("LayerAlbedo"), GEngine->DefaultTexture, SAMPLERTYPE_Color);

		// The double is offset on the GPU, and the bool selects between values of the GPU.
		const FValueRef Offset = Em.Cast(Em.Add(Origin, Em.Cast(Em.Vector3(U, V, U), MIR::FType::MakeDoubleVector(3))), MIR::FType::MakeFloatVector(3));
		const FValueRef Selected = Em.Select(Em.GreaterThan(Gain, Em.ConstantFloat(0.5f)), U, V);
		const FValueRef Sample = Em.TextureSample(Albedo, UV, false, {});
		return Em.Add(Em.Multiply(Sample, Tint), Em.Vector4(Em.Subscript(Offset, 0), Em.Subscript(Offset, 1), Em.Multiply(Selected, Half), Em.Subscript(Offset, 2)));
	});

	FTranslation Translation{ LayerTestShaderPlatform };
	FString Functions;
	if (!TranslateMaterialWithLayer(*this, Translation, *Material, Functions))
	{
		return false;
	}

	const int32 BodyStart = Functions.Find(TEXT("C1_L("), ESearchCase::CaseSensitive);
	const int32 BodyEnd = BodyStart == INDEX_NONE ? INDEX_NONE : Functions.Find(TEXT("return "), ESearchCase::CaseSensitive, ESearchDir::FromStart, BodyStart);
	UTEST_TRUE("the body is printed", BodyStart != INDEX_NONE && BodyEnd != INDEX_NONE);
	const FString BodyText = Functions.Mid(BodyStart, BodyEnd - BodyStart);

	UTEST_TRUE("inout context", Functions.Contains(TEXT("C1_L(inout FMaterialPixelParameters Parameters, int Buffer)")));
	UTEST_TRUE("numeric through DL_Load", Functions.Contains(TEXT("DL_Load(Buffer, 0)")));
	UTEST_TRUE("double through DL_Load", Functions.Contains(TEXT("MakeDFVector3(DL_Load(Buffer, ")));
	UTEST_TRUE("bool through DL_Load", Functions.Contains(TEXT("UnpackUniform_bool(asuint(DL_Load(Buffer, ")));
	UTEST_TRUE("texture", Functions.Contains(TEXT("DL_Texture2D(Buffer, 0)")) && Functions.Contains(TEXT("DL_Texture2DSampler(Buffer, 0)")));
	UTEST_FALSE("no material buffer read in the body", BodyText.Contains(MaterialTranslation::GetMaterialUBName(MIR::Stage_Compute)));
	UTEST_FALSE("no half region", Functions.Contains(TEXT("PreshaderHalf")));

	FMaterialModuleData const& Data = FMaterialModuleData::Get(Translation.Module);
	UTEST_EQUAL("two table data", Data.GetAllUniformTableData().Num(), 2);
	FMaterialUniformTableData const& Layer = Data.GetAllUniformTableData()[1];
	MIR::FUniformTableSettings const& Settings = Translation.Module.GetUniformTable(Layer.GetTable()).Settings;
	UTEST_TRUE("the layer MIR table is full precision with no vertex stage block", !Settings.bDefaultUniformsHalf && !Settings.bVertexStageUniformsFirst && !Settings.bAllowHalfUniforms);
	UTEST_TRUE("the layer table has no half regions", Layer.GetUniformTable().NumHalfHeadFloat4s == 0 && Layer.GetUniformTable().NumHalfTailFloat4s == 0);
	UTEST_TRUE("the layer owns its textures", Layer.OwnedReferencedTextures.IsSet());
	return true;
}

// A material layer cannot declare graph functions, their code would have no Buffer parameter to read the layer buffer with.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationGraphFunctionInLayerTest, "System.Engine.Materials.LayerTranslation.GraphFunctionInLayer", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationGraphFunctionInLayerTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	BuildMaterialWithLayer(*Material, [](FMaterialEmitter& Em)
	{
		const MIR::FType Float4 = MIR::FType::MakeFloatVector(4);

		MIR::FFunctionGraphDesc Desc;
		Desc.Name = TEXTVIEW("Nested");
		Desc.ReturnType = Float4;
		Desc.BodyStage = MIR::Stage_Compute;

		MIR::FFunction* Function = Em.BeginFunctionGraph(Desc);
		if (!Function)
		{
			return Em.ConstantZero(Float4);
		}
		(void)Em.EndFunctionGraph(Function, Em.ConstantZero(Float4));
		return Em.Call(Function, {});
	});

	FTranslation Translation{ LayerTestShaderPlatform };
	UTEST_FALSE("The material fails to translate", Translation.Translate(*Material));
	UTEST_TRUE("The graph function declared in the layer is reported", Translation.HasError(TEXT("A material layer cannot declare graph functions.")));
	return true;
}

// Material layers do not nest, and the name of the Buffer parameter is reserved whatever its case.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerTranslationLayerApiErrorsTest, "System.Engine.Materials.LayerTranslation.LayerApiErrors", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerTranslationLayerApiErrorsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerTranslationTests;

	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
		FTranslationTestHarness::AddTestOutput(*Material, [](FMaterialEmitter& Em)
		{
			const MIR::FType Float4 = MIR::FType::MakeFloatVector(4);
			MIR::FFunction* const Outer = MaterialTranslation::BeginMaterialLayer(Em, TEXTVIEW("Outer"), Float4);
			if (!Outer)
			{
				return;
			}
			(void)MaterialTranslation::BeginMaterialLayer(Em, TEXTVIEW("Inner"), Float4);
			(void)MaterialTranslation::EndMaterialLayer(Em, Outer, Em.ConstantZero(Float4));
		});

		FTranslation Translation{ LayerTestShaderPlatform };
		UTEST_FALSE("Nested, the material fails to translate", Translation.Translate(*Material));
		UTEST_TRUE("Nested, the inner layer is reported", Translation.HasError(TEXT("Material layers cannot nest")));
	}

	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
		FTranslationTestHarness::AddTestOutput(*Material, [](FMaterialEmitter& Em)
		{
			const MIR::FType Float4 = MIR::FType::MakeFloatVector(4);
			const MIR::FFunctionParameter Parameters[] = { { .Name = FName(TEXT("buffer")), .Type = Float4 } };
			(void)MaterialTranslation::BeginMaterialLayer(Em, TEXTVIEW("L"), Float4, Parameters);
		});

		FTranslation Translation{ LayerTestShaderPlatform };
		UTEST_FALSE("Reserved name, the material fails to translate", Translation.Translate(*Material));
		UTEST_TRUE("Reserved name, the parameter is reported", Translation.HasError(TEXT("the name is reserved for its buffer index")));
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
