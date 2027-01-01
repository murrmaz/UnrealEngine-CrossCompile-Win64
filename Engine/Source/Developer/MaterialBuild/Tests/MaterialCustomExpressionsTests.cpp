// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The custom HLSL and vertex interpolator expressions, which a cooker without Engine loads and translates.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialBuildTestEngineHost.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionSceneTexture.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Misc/ScopeExit.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "TestHarness.h"
#include "UObject/NaniteResearchStreamObjectVersion.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	// Adds a custom HLSL node without inputs. A new node has one unnamed input, which the translation skips.
	UMaterialExpressionCustom* AddCustom(UMaterial& Material, const TCHAR* Description, const TCHAR* Code, ECustomMaterialOutputType OutputType)
	{
		UMaterialExpressionCustom* Custom = AddExpression<UMaterialExpressionCustom>(Material);
		Custom->Description = Description;
		Custom->Code = Code;
		Custom->OutputType = OutputType;
		Custom->Inputs.Reset();
		return Custom;
	}
}

// Catches a class, struct or enum whose path isn't /Script/Engine, which saved materials name it by.
TEST_CASE("MaterialBuild::Custom::The types keep their Engine paths", "[MaterialBuild][Custom]")
{
	CHECK(UMaterialExpressionCustom::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionCustom"));
	CHECK(UMaterialExpressionVertexInterpolator::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionVertexInterpolator"));
	CHECK(FCustomInput::StaticStruct()->GetPathName() == TEXT("/Script/Engine.CustomInput"));
	CHECK(FCustomOutput::StaticStruct()->GetPathName() == TEXT("/Script/Engine.CustomOutput"));
	CHECK(FCustomDefine::StaticStruct()->GetPathName() == TEXT("/Script/Engine.CustomDefine"));
	CHECK(StaticEnum<ECustomMaterialOutputType>()->GetPathName() == TEXT("/Script/Engine.ECustomMaterialOutputType"));
	CHECK(StaticEnum<ECustomMaterialClipInstruction>()->GetPathName() == TEXT("/Script/Engine.ECustomMaterialClipInstruction"));
}

// Catches a node whose title or pins aren't the ones its properties describe.
TEST_CASE("MaterialBuild::Custom::The nodes show their description and inputs", "[MaterialBuild][Custom]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("Two inputs"), TEXT("return First + Second;"), CMOT_Float1);
	Custom->Inputs.SetNum(2);
	Custom->Inputs[0].InputName = TEXT("First");
	Custom->Inputs[1].InputName = TEXT("Second");

	TArray<FString> Captions;
	Custom->GetCaption(Captions);
	CHECK(Captions == TArray<FString>{ TEXT("Two inputs") });
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const TArrayView<FExpressionInput*> InputsView = Custom->GetInputsView();
PRAGMA_ENABLE_DEPRECATION_WARNINGS
	REQUIRE(InputsView.Num() == 2);
	CHECK(InputsView[0] == &Custom->Inputs[0].Input);
	CHECK(InputsView[1] == &Custom->Inputs[1].Input);
	CHECK(Custom->GetInput(1) == &Custom->Inputs[1].Input);
	CHECK(Custom->GetInput(2) == nullptr);
	CHECK(Custom->GetInputName(1) == FName(TEXT("Second")));
	CHECK(Custom->GetInputName(2).IsNone());

	UMaterialExpressionVertexInterpolator* Interpolator = AddExpression<UMaterialExpressionVertexInterpolator>(*Material);
	Captions.Reset();
	Interpolator->GetCaption(Captions);
	CHECK(Captions == TArray<FString>{ TEXT("VertexInterpolator") });
	CHECK(Interpolator->GetInput(0) == &Interpolator->Input);
	CHECK(Interpolator->GetInput(1) == nullptr);
}

// Catches a part of the node that doesn't reach the generated HLSL when no Engine is there.
TEST_CASE("MaterialBuild::Custom::The custom HLSL translates without Engine", "[MaterialBuild][Custom]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialEditorOnlyData& Inputs = *Material->GetEditorOnlyData();

	SECTION("The code, its input, defines, includes and preamble")
	{
		UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(*Material);
		Constant->R = 0.375f;
		UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("2 Tone blend"), TEXT("return Weight * CUSTOM_TEST_SCALE + PreambleHelper();"), CMOT_Float1);
		FCustomInput& Weight = Custom->Inputs.AddDefaulted_GetRef();
		Weight.InputName = TEXT("Weight");
		Weight.Input.Connect(0, Constant);
		Custom->AdditionalDefines.Add({ TEXT("CUSTOM_TEST_SCALE"), TEXT("0.625") });
		Custom->IncludeFilePaths.Add(TEXT("/Engine/Private/Random.ush"));
		Custom->Preamble = TEXT("float PreambleHelper() { return 0.0625f; }");
		Inputs.Roughness.Connect(0, Custom);

		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.MaterialSource.Contains(TEXT("return Weight * CUSTOM_TEST_SCALE + PreambleHelper();"), ESearchCase::CaseSensitive));
		CHECK(Translation.MaterialSource.Contains(TEXT("#define CUSTOM_TEST_SCALE 0.625"), ESearchCase::CaseSensitive));
		CHECK(Translation.MaterialSource.Contains(TEXT("#include \"/Engine/Private/Random.ush\""), ESearchCase::CaseSensitive));
		CHECK(Translation.MaterialSource.Contains(TEXT("float PreambleHelper() { return 0.0625f; }"), ESearchCase::CaseSensitive));
		// The function is named by the description, as an identifier.
		CHECK(Translation.MaterialSource.Contains(TEXT("_2_Tone_blend"), ESearchCase::CaseSensitive));
	}

	SECTION("An additional output has a pin of its own")
	{
		UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("TwoValues"), TEXT("SecondValue = 0.875f; return 0.125f;"), CMOT_Float1);
		FCustomOutput& Second = Custom->AdditionalOutputs.AddDefaulted_GetRef();
		Second.OutputName = TEXT("SecondValue");
		Second.OutputType = CMOT_Float1;
		Custom->RebuildOutputs();
		REQUIRE(Custom->Outputs.Num() == 2);
		CHECK(Custom->Outputs[1].OutputName == FName(TEXT("SecondValue")));
		CHECK(Custom->GetOutputValueType(1) == MCT_Float);
		Inputs.Roughness.Connect(1, Custom);

		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.MaterialSource.Contains(TEXT("SecondValue = 0.875f; return 0.125f;"), ESearchCase::CaseSensitive));
	}

	SECTION("The code names a scene texture by its input")
	{
		Material->MaterialDomain = MD_PostProcess;
		UMaterialExpressionSceneTexture* SceneTexture = AddExpression<UMaterialExpressionSceneTexture>(*Material);
		SceneTexture->SceneTextureId = PPI_CustomDepth;
		UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("ReadScene"),
			TEXT("return SceneTextureLookup(GetDefaultSceneTextureUV(Parameters, Scene.ID), Scene.ID, false).rgb;"), CMOT_Float3);
		FCustomInput& Scene = Custom->Inputs.AddDefaulted_GetRef();
		Scene.InputName = TEXT("Scene");
		Scene.Input.Connect(0, SceneTexture);
		Inputs.EmissiveColor.Connect(0, Custom);

		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		// The replacement keeps the original in a comment.
		CHECK(Translation.MaterialSource.Contains(
			TEXT("return SceneTextureLookup(GetDefaultSceneTextureUV(Parameters, /*Scene.ID=*/ PPI_CustomDepth), /*Scene.ID=*/ PPI_CustomDepth, false).rgb;"), ESearchCase::CaseSensitive));
	}

	SECTION("A define without a name is an error")
	{
		UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("BadDefine"), TEXT("return 1.0f;"), CMOT_Float1);
		Custom->AdditionalDefines.AddDefaulted();
		Inputs.Roughness.Connect(0, Custom);
		const FTranslation Translation = Translate(*Material);
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(TEXT("Define with index '0' has no valid name.")));
	}
}

// Catches a discard in the code that the shader compile isn't told about, or an override of the search that is ignored.
TEST_CASE("MaterialBuild::Custom::A discard in the code is found unless the node says otherwise", "[MaterialBuild][Custom]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("Discards"), TEXT("clip(-1); return 1.0f;"), CMOT_Float1);
	Material->GetEditorOnlyData()->Roughness.Connect(0, Custom);
	CHECK(Custom->HasPixelDiscard());
	const FTranslation Discarding = Translate(*Material);
	INFO(Discarding.AllErrors());
	REQUIRE(Discarding.bSucceeded);
	CHECK(Discarding.bUsesCustomHLSLPixelDiscard);

	Custom->ContainsClipInstruction = CMCI_No;
	CHECK_FALSE(Custom->HasPixelDiscard());
	const FTranslation Kept = Translate(*Material);
	INFO(Kept.AllErrors());
	REQUIRE(Kept.bSucceeded);
	CHECK_FALSE(Kept.bUsesCustomHLSLPixelDiscard);
	Custom->Code = TEXT("return 1.0f;");
	Custom->ContainsClipInstruction = CMCI_Search;
	CHECK_FALSE(Custom->HasPixelDiscard());
	Custom->ContainsClipInstruction = CMCI_Yes;
	CHECK(Custom->HasPixelDiscard());
}

// Catches an attribute that a cook leaves out because the material doesn't seem to write it: the code can write any of them.
TEST_CASE("MaterialBuild::Custom::A node that outputs material attributes counts as writing every property", "[MaterialBuild][Custom]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->bUseMaterialAttributes = true;
	UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("Attributes"), TEXT("return 1.0f;"), CMOT_Float1);
	Material->UpdateCachedExpressionData();
	CHECK_FALSE(Material->GetCachedExpressionData().IsPropertyConnected(MP_WorldPositionOffset));

	Custom->OutputType = CMOT_MaterialAttributes;
	Material->UpdateCachedExpressionData();
	CHECK(Material->GetCachedExpressionData().IsPropertyConnected(MP_WorldPositionOffset));
	CHECK(Custom->IsResultMaterialAttributes(0, {}));
}

// Catches an edit of the pins that leaves the graph node as it was, or an input name that isn't an HLSL identifier.
TEST_CASE("MaterialBuild::Custom::An edit of the pins rebuilds the graph node", "[MaterialBuild][Custom]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	// An edit to an expression of a preview material doesn't go on to the material's PostEditChangeProperty.
	Material->bIsPreviewMaterial = true;
	UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("Edited"), TEXT("return 1.0f;"), CMOT_Float1);
	Custom->Inputs.AddDefaulted_GetRef().InputName = TEXT("Base Color Tint");

	FRecordingHost Host;
	SetEngineHost(&Host);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	FProperty* InputsProperty = Custom->GetClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialExpressionCustom, Inputs));
	FProperty* NameProperty = FCustomInput::StaticStruct()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(FCustomInput, InputName));
	REQUIRE(InputsProperty);
	REQUIRE(NameProperty);
	FPropertyChangedEvent NameEvent(NameProperty, EPropertyChangeType::ValueSet);
	NameEvent.SetActiveMemberProperty(InputsProperty);
	Custom->PostEditChangeProperty(NameEvent);
	CHECK(Custom->Inputs[0].InputName == FName(TEXT("BaseColorTint")));
	CHECK(Host.NumReconstructedNodes == 1);

	// The code has no pins.
	FProperty* CodeProperty = Custom->GetClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialExpressionCustom, Code));
	REQUIRE(CodeProperty);
	FPropertyChangedEvent CodeEvent(CodeProperty, EPropertyChangeType::ValueSet);
	Custom->PostEditChangeProperty(CodeEvent);
	CHECK(Host.NumReconstructedNodes == 1);
}

// Catches a load without Engine that keeps code of an old material as it was, which no longer compiles.
TEST_CASE("MaterialBuild::Custom::The code of an old material is updated when it loads", "[MaterialBuild][Custom]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const TCHAR* OldCode = TEXT("return ResolvedView.WorldCameraOrigin + View.PreViewTranslation;");
	UMaterialExpressionCustom* Saved = AddCustom(*Material, TEXT("Old"), OldCode, CMOT_Float3);
	TArray<uint8> Bytes;
	{
		FMemoryWriter Writer(Bytes, /*bIsPersistent*/ true);
		FObjectAndNameAsStringProxyArchive Archive(Writer, /*bInLoadIfFindFails*/ false);
		Saved->Serialize(Archive);
	}

	const auto Load = [&Material, &Bytes](bool bOld)
	{
		UMaterialExpressionCustom* Loaded = AddExpression<UMaterialExpressionCustom>(*Material);
		FMemoryReader Reader(Bytes, /*bIsPersistent*/ true);
		if (bOld)
		{
			Reader.SetCustomVersion(FNaniteResearchStreamObjectVersion::GUID, FNaniteResearchStreamObjectVersion::LWCTypesInShaders - 1, TEXT("Old"));
		}
		FObjectAndNameAsStringProxyArchive Archive(Reader, /*bInLoadIfFindFails*/ false);
		Loaded->Serialize(Archive);
		return Loaded;
	};

	CHECK(Load(false)->Code == OldCode);
	const UMaterialExpressionCustom* Updated = Load(true);
	CHECK(Updated->Code == TEXT("return DFDemote(ResolvedView.WorldCameraOrigin) + DFDemote(ResolvedView.PreViewTranslation);"));
	// The node keeps the original in its comment.
	CHECK(Updated->Desc.Contains(OldCode));
}

// Catches a vertex interpolator that is lost without Engine, or that runs its input in the pixel shader.
TEST_CASE("MaterialBuild::Custom::A vertex interpolator runs its input in the vertex shader", "[MaterialBuild][Custom]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionCustom* Custom = AddCustom(*Material, TEXT("VertexWork"), TEXT("return 0.375f;"), CMOT_Float1);
	UMaterialExpressionVertexInterpolator* Interpolator = AddExpression<UMaterialExpressionVertexInterpolator>(*Material);
	Interpolator->Input.Connect(0, Custom);
	UMaterialEditorOnlyData& Inputs = *Material->GetEditorOnlyData();

	// The body of the function that fills the interpolators, which only the vertex shader calls.
	const auto GetInterpolatorsBody = [](const FString& Source)
	{
		const int32 Start = Source.Find(TEXT("void GetCustomInterpolators("), ESearchCase::CaseSensitive);
		REQUIRE(Start != INDEX_NONE);
		return Source.Mid(Start, Source.Find(TEXT("\n}"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start) - Start);
	};

	Inputs.Roughness.Connect(0, Custom);
	const FTranslation Direct = Translate(*Material);
	INFO(Direct.AllErrors());
	REQUIRE(Direct.bSucceeded);
	CHECK_FALSE(GetInterpolatorsBody(Direct.MaterialSource).Contains(TEXT("VertexWork"), ESearchCase::CaseSensitive));

	Inputs.Roughness.Connect(0, Interpolator);
	const FTranslation Interpolated = Translate(*Material);
	INFO(Interpolated.AllErrors());
	REQUIRE(Interpolated.bSucceeded);
	CHECK(GetInterpolatorsBody(Interpolated.MaterialSource).Contains(TEXT("VertexWork"), ESearchCase::CaseSensitive));
	CHECK(Material->GetCachedExpressionData().bHasVertexInterpolator);

	Interpolator->Input.Expression = nullptr;
	CHECK_FALSE(Translate(*Material).bSucceeded);
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
