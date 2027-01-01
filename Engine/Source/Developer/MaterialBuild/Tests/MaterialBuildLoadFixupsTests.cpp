// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The load migrations of old material content that the Engine-free default host runs: the SM6 pin of feature level
// switches, refraction set through Make Material Attributes nodes, and the output indices of inputs that come from Break
// Material Attributes nodes. Each test builds the content as an asset saved by an old version holds it, and loads it
// through the default host.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildLoadFixups.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionFeatureLevelSwitch.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"

namespace UE::MaterialBuild::Tests
{

TEST_CASE("MaterialBuild::LoadFixups::FeatureLevelSwitchGetsSM6Pin", "[MaterialBuild][LoadFixups]")
{
	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage());
	UMaterialEditorOnlyData* EditorOnly = Material->GetEditorOnlyData();
	REQUIRE(EditorOnly);

	// A switch saved before SM6 existed: only SM5 is connected.
	UMaterialExpressionConstant* Value = NewObject<UMaterialExpressionConstant>(Material);
	UMaterialExpressionFeatureLevelSwitch* Switch = NewObject<UMaterialExpressionFeatureLevelSwitch>(Material);
	Switch->Inputs[ERHIFeatureLevel::SM5].Connect(0, Value);
	REQUIRE_FALSE(Switch->Inputs[ERHIFeatureLevel::SM6].IsConnected());
	EditorOnly->ExpressionCollection.Expressions = { Value, Switch };

	CHECK(GetEngineHost().FixFeatureLevelNodesForSM6(EditorOnly->ExpressionCollection.Expressions));
	CHECK(Switch->Inputs[ERHIFeatureLevel::SM6].IsConnected());
	CHECK(Switch->Inputs[ERHIFeatureLevel::SM6].Expression == Value);

	// Nothing is left to fix the second time.
	CHECK_FALSE(GetEngineHost().FixFeatureLevelNodesForSM6(EditorOnly->ExpressionCollection.Expressions));

	// A switch that already has its own SM6 input keeps it.
	UMaterialExpressionConstant* Other = NewObject<UMaterialExpressionConstant>(Material);
	UMaterialExpressionFeatureLevelSwitch* Own = NewObject<UMaterialExpressionFeatureLevelSwitch>(Material);
	Own->Inputs[ERHIFeatureLevel::SM5].Connect(0, Value);
	Own->Inputs[ERHIFeatureLevel::SM6].Connect(0, Other);
	EditorOnly->ExpressionCollection.Expressions = { Own };
	CHECK_FALSE(GetEngineHost().FixFeatureLevelNodesForSM6(EditorOnly->ExpressionCollection.Expressions));
	CHECK(Own->Inputs[ERHIFeatureLevel::SM6].Expression == Other);
}

TEST_CASE("MaterialBuild::LoadFixups::RefractionThroughMakeMaterialAttributes", "[MaterialBuild][LoadFixups]")
{
	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage());
	UMaterialEditorOnlyData* EditorOnly = Material->GetEditorOnlyData();
	REQUIRE(EditorOnly);

	// A material whose output is a Make Material Attributes node that leaves refraction alone: the root refraction input is not plugged.
	UMaterialExpressionMakeMaterialAttributes* Make = NewObject<UMaterialExpressionMakeMaterialAttributes>(Material);
	EditorOnly->ExpressionCollection.Expressions = { Make };
	EditorOnly->MaterialAttributes.Connect(0, Make);
	CHECK_FALSE(GetEngineHost().IsRefractionPinPluggedIn(*Material));

	// The node sets refraction: the material refracts although its own input is unplugged.
	UMaterialExpressionConstant* Index = NewObject<UMaterialExpressionConstant>(Material);
	EditorOnly->ExpressionCollection.Expressions.Add(Index);
	Make->Refraction.Connect(0, Index);
	CHECK(GetEngineHost().IsRefractionPinPluggedIn(*Material));
}

TEST_CASE("MaterialBuild::LoadFixups::RefractionThroughFunctionCall", "[MaterialBuild][LoadFixups]")
{
	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage());
	UMaterialEditorOnlyData* EditorOnly = Material->GetEditorOnlyData();
	REQUIRE(EditorOnly);

	// The Make Material Attributes node that sets refraction is in a function that the material calls.
	UMaterialFunction* Function = NewObject<UMaterialFunction>(GetTransientPackage());
	UMaterialExpressionMakeMaterialAttributes* Make = NewObject<UMaterialExpressionMakeMaterialAttributes>(Function);
	UMaterialExpressionConstant* Index = NewObject<UMaterialExpressionConstant>(Function);
	Make->Refraction.Connect(0, Index);
	Function->GetEditorOnlyData()->ExpressionCollection.Expressions = { Make, Index };
	UMaterialExpressionMaterialFunctionCall* Call = NewObject<UMaterialExpressionMaterialFunctionCall>(Material);
	Call->MaterialFunction = Function;
	EditorOnly->ExpressionCollection.Expressions = { Call };
	EditorOnly->MaterialAttributes.Expression = Call;   // a call without a loaded function has no outputs to Connect to
	REQUIRE(Function->GetExpressions().Num() == 2);
	int32 NumVisited = 0;
	Material->GetPartial<FMaterialBuildData>().ForEachExpressionInMaterialAndFunctions([&NumVisited](UMaterialExpression*) { ++NumVisited; return true; });
	CHECK(NumVisited == 3);
	CHECK(GetEngineHost().IsRefractionPinPluggedIn(*Material));
}

// An asset saved before the tessellation parameters were removed holds output indices that the load remaps. The linker
// versions of a loaded package can't be set from a test, so the versions are passed.
TEST_CASE("MaterialBuild::LoadFixups::BreakOutputIndicesOfOldAsset", "[MaterialBuild][LoadFixups]")
{
	const FPackageFileVersion Current = GPackageFileUEVersion;
	const int32 RenderVersion = FRenderingObjectVersion::LatestVersion;
	const int32 OldUE5Version = FUE5MainStreamObjectVersion::RemovingTessellationParameters - 1;

	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage());
	UMaterialEditorOnlyData* EditorOnly = Material->GetEditorOnlyData();
	REQUIRE(EditorOnly);
	UMaterialExpressionBreakMaterialAttributes* Break = NewObject<UMaterialExpressionBreakMaterialAttributes>(Material);

	auto Plug = [Break](FExpressionInput& Input, int32 OutputIndex)
	{
		Input.Expression = Break;
		Input.OutputIndex = OutputIndex;
	};
	Plug(EditorOnly->Roughness, 13);       // an output after the removed pair
	Plug(EditorOnly->Metallic, 11);        // MP_WorldDisplacement, removed
	Plug(EditorOnly->Specular, 12);        // MP_TessellationMultiplier, removed
	Plug(EditorOnly->BaseColor, 3);        // before the removed pair

	// The current versions of a transient material change nothing, through the default host.
	GetEngineHost().ReorderMaterialAttributeInputs(*Material);
	CHECK(EditorOnly->Roughness.OutputIndex == 13);
	CHECK(EditorOnly->Metallic.Expression == Break);

	UE::MaterialBuild::ReorderMaterialAttributeInputs(*Material, Current, RenderVersion, OldUE5Version);

	CHECK(EditorOnly->Roughness.Expression == Break);
	CHECK(EditorOnly->Roughness.OutputIndex == 11);
	CHECK(EditorOnly->Metallic.Expression == nullptr);
	CHECK(EditorOnly->Specular.Expression == nullptr);
	CHECK(EditorOnly->BaseColor.Expression == Break);
	CHECK(EditorOnly->BaseColor.OutputIndex == 3);

	// Content saved by the current version is left alone.
	Plug(EditorOnly->Roughness, 13);
	UE::MaterialBuild::ReorderMaterialAttributeInputs(*Material, Current, RenderVersion, FUE5MainStreamObjectVersion::LatestVersion);
	CHECK(EditorOnly->Roughness.OutputIndex == 13);
}

// UMaterialExpression::Serialize remaps each of its inputs with this function and the versions of the archive. The test calls
// the function with old versions; it does not serialize an old archive.
TEST_CASE("MaterialBuild::LoadFixups::BreakOutputIndexOfExpressionInput", "[MaterialBuild][LoadFixups]")
{
	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage());
	UMaterialExpressionBreakMaterialAttributes* Break = NewObject<UMaterialExpressionBreakMaterialAttributes>(Material);
	const FPackageFileVersion Current = GPackageFileUEVersion;
	const int32 RenderVersion = FRenderingObjectVersion::LatestVersion;

	FExpressionInput Input;
	Input.Expression = Break;
	Input.OutputIndex = 14;
	UE::MaterialBuild::ReorderMaterialAttributeInput(&Input, Current, RenderVersion, FUE5MainStreamObjectVersion::RemovingTessellationParameters - 1);
	CHECK(Input.Expression == Break);
	CHECK(Input.OutputIndex == 12);

	// An input of another expression type keeps its index.
	UMaterialExpressionConstant* Constant = NewObject<UMaterialExpressionConstant>(Material);
	FExpressionInput Other;
	Other.Expression = Constant;
	Other.OutputIndex = 14;
	UE::MaterialBuild::ReorderMaterialAttributeInput(&Other, Current, RenderVersion, FUE5MainStreamObjectVersion::RemovingTessellationParameters - 1);
	CHECK(Other.OutputIndex == 14);
}

// A Make Material Attributes expression saved before the tessellation parameters were removed, loaded through
// UMaterialExpression::Serialize: its inputs that come from a Break Material Attributes node are remapped as they load.
TEST_CASE("MaterialBuild::LoadFixups::SerializeRemapsBreakInputsOfOldArchive", "[MaterialBuild][LoadFixups]")
{
	UMaterialExpressionBreakMaterialAttributes* Break = NewObject<UMaterialExpressionBreakMaterialAttributes>(GetTransientPackage());
	UMaterialExpressionMakeMaterialAttributes* Saved = NewObject<UMaterialExpressionMakeMaterialAttributes>(GetTransientPackage());
	Saved->Roughness.Expression = Break;
	Saved->Roughness.OutputIndex = 13;   // an output after the removed pair
	Saved->Metallic.Expression = Break;
	Saved->Metallic.OutputIndex = 12;    // MP_TessellationMultiplier, removed
	Saved->BaseColor.Expression = Break;
	Saved->BaseColor.OutputIndex = 3;    // before the removed pair

	// The inputs are written as they are, with the current versions.
	TArray<uint8> Bytes;
	{
		FMemoryWriter Writer(Bytes);
		FObjectAndNameAsStringProxyArchive Archive(Writer, false);
		Saved->Serialize(Archive);
	}
	REQUIRE(Bytes.Num() > 0);

	auto Load = [&Bytes](int32 UE5MainVersion)
	{
		UMaterialExpressionMakeMaterialAttributes* Loaded = NewObject<UMaterialExpressionMakeMaterialAttributes>(GetTransientPackage());
		FMemoryReader Reader(Bytes);
		Reader.SetCustomVersion(FUE5MainStreamObjectVersion::GUID, UE5MainVersion, TEXT("UE5Main"));
		Reader.SetCustomVersion(FRenderingObjectVersion::GUID, FRenderingObjectVersion::LatestVersion, TEXT("Rendering"));
		FObjectAndNameAsStringProxyArchive Archive(Reader, false);
		Loaded->Serialize(Archive);
		return Loaded;
	};

	// Saved before the removal: the remap applies to the input of the removed output, and to the ones around it.
	UMaterialExpressionMakeMaterialAttributes* Old = Load(FUE5MainStreamObjectVersion::RemovingTessellationParameters - 1);
	CHECK(Old->Roughness.Expression == Break);
	CHECK(Old->Roughness.OutputIndex == 11);
	CHECK(Old->Metallic.Expression == nullptr);
	CHECK(Old->BaseColor.Expression == Break);
	CHECK(Old->BaseColor.OutputIndex == 3);

	// Saved by the current version: the same bytes load as they are.
	UMaterialExpressionMakeMaterialAttributes* Current = Load(FUE5MainStreamObjectVersion::LatestVersion);
	CHECK(Current->Roughness.Expression == Break);
	CHECK(Current->Roughness.OutputIndex == 13);
	CHECK(Current->Metallic.Expression == Break);
}

} // namespace UE::MaterialBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
