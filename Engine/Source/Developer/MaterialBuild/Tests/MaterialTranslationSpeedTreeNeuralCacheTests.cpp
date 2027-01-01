// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The SpeedTree, neural network and material cache field parameter expressions, which a cooker without Engine loads and translates.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialTranslationTestHelpers.h"
#include "MaterialValueType.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionNeuralPostProcessNode.h"
#include "Materials/MaterialExpressionSpeedTree.h"
#include "Serialization/ArchiveUObject.h"
#include "Serialization/StructuredArchive.h"
#include "TestHarness.h"
#include "UObject/ObjectVersion.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	FString SncCaption(const UMaterialExpression* Expression)
	{
		TArray<FString> Captions;
		Expression->GetCaption(Captions);
		return FString::Join(Captions, TEXT(" "));
	}

	bool SncCanEdit(const UMaterialExpression* Expression, const TCHAR* PropertyName)
	{
		const FProperty* Property = Expression->GetClass()->FindPropertyByName(PropertyName);
		REQUIRE(Property != nullptr);
		return Expression->CanEditChange(Property);
	}

	// The lines of the generated source that hold Text and not the declarations of the material template.
	FString SncCalls(const FTranslation& Translation, const TCHAR* Text)
	{
		TArray<FString> Lines;
		Translation.MaterialSource.ParseIntoArrayLines(Lines);
		FString Calls;
		for (const FString& Line : Lines)
		{
			if (Line.Contains(Text, ESearchCase::CaseSensitive) && !Line.Contains(TEXT("FMaterialVertexParameters Parameters")))
			{
				Calls += Line.TrimStartAndEnd() + TEXT("\n");
			}
		}
		return Calls;
	}

	FTranslation SncTranslate(UMaterial& Material)
	{
		FTranslation Translation = Translate(Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		return Translation;
	}

	// Loads nothing, but has the version of an old package, so that a Serialize runs only its version fixups.
	class FOldVersionArchive final : public FArchiveUObject
	{
	public:
		explicit FOldVersionArchive(int32 UE4Version)
		{
			SetUEVer(FPackageFileVersion::CreateUE4Version(UE4Version));
		}
	};
}

// Saved materials and config name the classes and enums by their /Script/Engine paths.
TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::The classes and enums keep their Engine paths", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	CHECK(UMaterialExpressionSpeedTree::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSpeedTree"));
	CHECK(UMaterialExpressionNeuralNetworkInput::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionNeuralNetworkInput"));
	CHECK(UMaterialExpressionNeuralNetworkOutput::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionNeuralNetworkOutput"));
	CHECK(UMaterialExpressionMaterialCacheFieldParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionMaterialCacheFieldParameter"));

	CHECK(StaticEnum<ESpeedTreeGeometryType>()->GetPathName() == TEXT("/Script/Engine.ESpeedTreeGeometryType"));
	CHECK(StaticEnum<ESpeedTreeWindType>()->GetPathName() == TEXT("/Script/Engine.ESpeedTreeWindType"));
	CHECK(StaticEnum<ESpeedTreeLODType>()->GetPathName() == TEXT("/Script/Engine.ESpeedTreeLODType"));
	CHECK(StaticEnum<ENeuralIndexType>()->GetPathName() == TEXT("/Script/Engine.ENeuralIndexType"));
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::The captions and pins follow the settings", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	CHECK(SncCaption(AddExpression<UMaterialExpressionSpeedTree>(*Material)) == TEXT("SpeedTree"));

	UMaterialExpressionNeuralNetworkInput* Input = AddExpression<UMaterialExpressionNeuralNetworkInput>(*Material);
	CHECK(SncCaption(Input) == TEXT("Neural Input (Texture)"));
	Input->NeuralIndexType = NIT_BufferIndex;
	CHECK(SncCaption(Input) == TEXT("Neural Input (Buffer)"));
	CHECK(Input->Outputs.IsEmpty());
	CHECK(Input->GetNumOutputs() == 3);
	CHECK(Input->GetFunctionName() == TEXT("GetNeuralInput"));
	CHECK(Input->GetInputValueType(0) == MCT_Float4);
	CHECK(Input->GetInputValueType(1) == MCT_Float3);
	CHECK(Input->GetInputValueType(2) == MCT_Float1);

	UMaterialExpressionNeuralNetworkOutput* Output = AddExpression<UMaterialExpressionNeuralNetworkOutput>(*Material);
	CHECK(SncCaption(Output) == TEXT("Neural Output (Texture)"));
	CHECK(Output->GetInputValueType(0) == MCT_Float2);
	Output->NeuralIndexType = NIT_BufferIndex;
	CHECK(SncCaption(Output) == TEXT("Neural Output (Buffer)"));
	CHECK(Output->GetInputValueType(0) == MCT_Float4);
	REQUIRE(Output->Outputs.Num() == 1);
	CHECK(Output->Outputs[0].OutputName == TEXT("RGBA"));
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::Only the SpeedTree properties its geometry uses are editable", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSpeedTree* SpeedTree = AddExpression<UMaterialExpressionSpeedTree>(*Material);

	SpeedTree->GeometryType = STG_Leaf;
	CHECK(SncCanEdit(SpeedTree, TEXT("LODType")));
	CHECK_FALSE(SncCanEdit(SpeedTree, TEXT("BillboardThreshold")));
	SpeedTree->GeometryType = STG_Billboard;
	CHECK_FALSE(SncCanEdit(SpeedTree, TEXT("LODType")));
	CHECK(SncCanEdit(SpeedTree, TEXT("BillboardThreshold")));
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::A SpeedTree node from before version 7 gets the new wind type", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSpeedTree* SpeedTree = AddExpression<UMaterialExpressionSpeedTree>(*Material);
	const auto SerializeFrom = [SpeedTree](ESpeedTreeWindType WindType, int32 UE4Version) -> ESpeedTreeWindType
	{
		SpeedTree->WindType = WindType;
		FOldVersionArchive Archive(UE4Version);
		SpeedTree->Serialize(FStructuredArchiveFromArchive(Archive).GetSlot().EnterRecord());
		return SpeedTree->WindType;
	};

	const int32 OldVersion = VER_UE4_SPEEDTREE_WIND_V7 - 1;
	CHECK(SerializeFrom(STW_None, OldVersion) == STW_None);
	CHECK(SerializeFrom(STW_Fastest, OldVersion) == STW_Better);
	CHECK(SerializeFrom(STW_Fast, OldVersion) == STW_Palm);
	CHECK(SerializeFrom(STW_Better, OldVersion) == STW_Best);
	CHECK(SerializeFrom(STW_Fastest, VER_UE4_SPEEDTREE_WIND_V7) == STW_Fastest);
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::SpeedTree moves the vertices by its settings", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSpeedTree* SpeedTree = AddExpression<UMaterialExpressionSpeedTree>(*Material);
	Material->GetEditorOnlyData()->WorldPositionOffset.Connect(0, SpeedTree);
	const auto Calls = [&Material]() { return SncCalls(SncTranslate(*Material), TEXT("SpeedTreeVertexOffset(")); };

	SpeedTree->GeometryType = STG_Frond;
	SpeedTree->WindType = STW_Palm;
	SpeedTree->LODType = STLOD_Smooth;
	SpeedTree->BillboardThreshold = 0.625f;
	const FString Default = Calls();
	INFO(Default);
	CHECK(Default.Contains(TEXT("GetSpeedTreeVertexOffset(Parameters, 1, 5, 1, 0.625")));
	CHECK(Default.Contains(TEXT("false")));
	CHECK_FALSE(Default.Contains(TEXT("true")));

	// Only with the setting does the offset of the previous frame use the wind of that frame, which costs more per vertex.
	const auto PreviousFrameCalls = [&Material]() { return SncCalls(SncTranslate(*Material), TEXT("GetPrevSpeedTreeVertexOffset(")); };
	CHECK(PreviousFrameCalls().IsEmpty());
	SpeedTree->bAccurateWindVelocities = true;
	CHECK_FALSE(PreviousFrameCalls().IsEmpty());
	CHECK(Calls().Contains(TEXT("GetSpeedTreeVertexOffset(")));

	UMaterialExpressionConstant3Vector* Bend = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
	Bend->Constant = FLinearColor(0.25f, 0.5f, 0.75f);
	SpeedTree->ExtraBendWS.Connect(0, Bend);
	const FString Bent = Calls();
	INFO(Bent);
	CHECK(Bent.Contains(TEXT("true")));
	CHECK(Bent.Contains(TEXT("0.75")));
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::SpeedTree is refused outside the vertex stage", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, AddExpression<UMaterialExpressionSpeedTree>(*Material));
	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	CHECK_FALSE(Translation.bSucceeded);
	CHECK(Translation.HasError(TEXT("SpeedTree")));
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::The neural input writes its three custom outputs", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->MaterialDomain = MD_PostProcess;
	UMaterialExpressionNeuralNetworkInput* Input = AddExpression<UMaterialExpressionNeuralNetworkInput>(*Material);

	// Without inputs: the viewport UV as the index, gray as the value and a full mask.
	const FString Texture = SncTranslate(*Material).MaterialSource;
	for (const TCHAR* Name : { TEXT("GetNeuralInput0"), TEXT("GetNeuralInput1"), TEXT("GetNeuralInput2"), TEXT("HAVE_GetNeuralInput1") })
	{
		INFO(Name);
		CHECK(Texture.Contains(Name, ESearchCase::CaseSensitive));
	}

	// A buffer index starts at batch 0, a texture index has no batch.
	Input->NeuralIndexType = NIT_BufferIndex;
	const FString Buffer = SncTranslate(*Material).MaterialSource;
	CHECK(Buffer != Texture);

	// A connected index is used as it is for a buffer. For a texture its batch is replaced.
	UMaterialExpressionConstant4Vector* Index = AddExpression<UMaterialExpressionConstant4Vector>(*Material);
	Index->Constant = FLinearColor(0.1875f, 0.3125f, 0.4375f, 0.5625f);
	Input->Coordinates.Connect(0, Index);
	const FString ConnectedBuffer = SncTranslate(*Material).MaterialSource;
	CHECK(ConnectedBuffer.Contains(TEXT("0.1875")));
	CHECK(ConnectedBuffer.Contains(TEXT("0.5625")));
	Input->NeuralIndexType = NIT_TextureIndex;
	const FString ConnectedTexture = SncTranslate(*Material).MaterialSource;
	CHECK_FALSE(ConnectedTexture.Contains(TEXT("0.1875")));
	CHECK(ConnectedTexture.Contains(TEXT("0.5625")));
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::The neural output is read in post process materials only", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->MaterialDomain = MD_PostProcess;
	CHECK_FALSE(SncTranslate(*Material).bUsedWithNeuralNetworks);

	UMaterialExpressionNeuralNetworkOutput* Output = AddExpression<UMaterialExpressionNeuralNetworkOutput>(*Material);
	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Output);

	// Without coordinates it reads at the viewport UV.
	const FTranslation Default = SncTranslate(*Material);
	CHECK(Default.bUsedWithNeuralNetworks);
	CHECK_FALSE(SncCalls(Default, TEXT("NeuralTextureOutput(Parameters")).IsEmpty());

	UMaterialExpressionConstant2Vector* Coordinates = AddExpression<UMaterialExpressionConstant2Vector>(*Material);
	Coordinates->R = 0.1875f;
	Coordinates->G = 0.3125f;
	Output->Coordinates.Connect(0, Coordinates);
	const FString Connected = SncCalls(SncTranslate(*Material), TEXT("NeuralTextureOutput(Parameters"));
	INFO(Connected);
	CHECK(Connected.Contains(TEXT("0.1875")));
	CHECK(SncCalls(SncTranslate(*Material), TEXT("NeuralBufferOutput(Parameters")).IsEmpty());

	Material->MaterialDomain = MD_Surface;
	const FTranslation Surface = Translate(*Material);
	INFO(Surface.AllErrors());
	CHECK_FALSE(Surface.bSucceeded);
	CHECK_FALSE(Surface.Errors.IsEmpty());
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::A neural output with a buffer index reads the buffer", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->MaterialDomain = MD_PostProcess;
	UMaterialExpressionNeuralNetworkOutput* Output = AddExpression<UMaterialExpressionNeuralNetworkOutput>(*Material);
	Output->NeuralIndexType = NIT_BufferIndex;
	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Output);

	// Without an index it reads batch 0 and channel 0 at the viewport UV.
	const FTranslation Default = SncTranslate(*Material);
	CHECK(Default.bUsedWithNeuralNetworks);
	CHECK_FALSE(SncCalls(Default, TEXT("NeuralBufferOutput(Parameters")).IsEmpty());
	CHECK(SncCalls(Default, TEXT("NeuralTextureOutput(Parameters")).IsEmpty());

	// All four components of a connected index are used, in their order: batch, channel and position.
	UMaterialExpressionConstant4Vector* Index = AddExpression<UMaterialExpressionConstant4Vector>(*Material);
	Index->Constant = FLinearColor(0.1875f, 0.3125f, 0.4375f, 0.5625f);
	Output->Coordinates.Connect(0, Index);
	const FTranslation Connected = SncTranslate(*Material);
	const FString Read = SncCalls(Connected, TEXT("NeuralBufferOutput(Parameters"));
	INFO(Read);
	int32 LastPosition = INDEX_NONE;
	for (const TCHAR* Component : { TEXT("0.1875"), TEXT("0.3125"), TEXT("0.4375"), TEXT("0.5625") })
	{
		INFO(Component);
		const int32 Position = Read.Find(Component, ESearchCase::CaseSensitive);
		CHECK(Position > LastPosition);
		LastPosition = Position;
	}
	CHECK(SncCalls(Connected, TEXT("NeuralTextureOutput(Parameters")).IsEmpty());
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::A SpeedTree material is keyed on the SpeedTree shader file", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const auto IsKeyed = [&Material]()
	{
		Material->UpdateCachedExpressionData();
		return Material->GetCachedExpressionData().EditorOnlyData->ExpressionIncludeFilePaths.Contains(TEXT("/Engine/Private/SpeedTreeCommon.ush"));
	};
	CHECK_FALSE(IsKeyed());
	AddExpression<UMaterialExpressionSpeedTree>(*Material);
	CHECK(IsKeyed());
}

TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::The material cache field parameter is a parameter of its material", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionMaterialCacheFieldParameter* Parameter = AddExpression<UMaterialExpressionMaterialCacheFieldParameter>(*Material);
	CHECK(Parameter->HasAParameterName());
	CHECK(Parameter->GetOutputValueType(0) == MCT_MaterialCacheField);
	REQUIRE(Parameter->Outputs.Num() == 1);
	CHECK_FALSE(Parameter->bShowOutputNameOnPin);

	Parameter->SetEditableName(TEXT("Field"));
	CHECK(Parameter->GetParameterName() == TEXT("Field"));
	CHECK(Parameter->GetEditableName() == TEXT("Field"));
	CHECK(SncCaption(Parameter) == TEXT("Material Cache Field Parameter 'Field'"));
	TArray<FString> ToolTip;
	Parameter->GetExpressionToolTip(ToolTip);
	CHECK_FALSE(ToolTip.IsEmpty());

	Parameter->Group = TEXT("Group");
	Parameter->SortPriority = 7;
	FMaterialParameterMetadata Meta;
	REQUIRE(Parameter->GetParameterValue(Meta));
	CHECK(Meta.Value.Type == EMaterialParameterType::MaterialCacheField);
	CHECK(Meta.Group == TEXT("Group"));
	CHECK(Meta.SortPriority == 7);

	// The names stay unique even when the caller allows a duplicate.
	UMaterialExpressionMaterialCacheFieldParameter* Second = AddExpression<UMaterialExpressionMaterialCacheFieldParameter>(*Material);
	Second->SetParameterName(TEXT("Field"));
	Second->ValidateParameterName(true);
	CHECK(Second->GetParameterName() != Parameter->GetParameterName());
}

// A field is an input of a material cache sample. It has no value of its own, so an input that takes a number must say so,
// not cook a shader with another value.
TEST_CASE("MaterialBuild::SpeedTreeNeuralCache::A material cache field connected to a number fails with an error", "[MaterialBuild][SpeedTreeNeuralCache]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionMaterialCacheFieldParameter* Parameter = AddExpression<UMaterialExpressionMaterialCacheFieldParameter>(*Material);
	Parameter->ParameterName = TEXT("Field");
	Material->GetEditorOnlyData()->Roughness.Connect(0, Parameter);
	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	CHECK_FALSE(Translation.bSucceeded);
	// The type of the value, which only the failed conversion names.
	CHECK(Translation.HasError(TEXT("'FMaterialCacheField'")));
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
