// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The scalar and vector parameter expressions MaterialBuild owns: their construction, name validation in a material, values,
// captions, edits that reach the engine host, and their saved form at their /Script/Engine paths.
//
// Not run here: an edit to a parameter of a material that isn't a preview material, which goes on to the material's own
// PostEditChangeProperty.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialParameterExpressionTestTypes.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Misc/ScopeExit.h"
#include "PrimitiveUniformShaderConstants.h"
#include "Serialization/ObjectReader.h"
#include "Serialization/ObjectWriter.h"
#include "Shader/ShaderTypes.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::MaterialBuild::Tests::MaterialParameterExpressions
{

// Records the parameter edits the expressions hand to the engine host, and passes every call on to the host it replaces.
class FRecordingEngineHost final : public IMaterialBuildEngineHost
{
public:
	struct FDefaultChange
	{
		UMaterialExpression* Expression;
		EMaterialParameterType Type;
		FName ParameterName;
		FLinearColor Value;
	};
	TArray<FDefaultChange> DefaultChanges;
	TArray<UMaterialExpression*> ReconstructedNodes;

	explicit FRecordingEngineHost(IMaterialBuildEngineHost& InInner)
		: Inner(InInner)
	{
	}

	virtual FMaterialUpdateContext* BeginMaterialUpdate(uint32 Options, EShaderPlatform ShaderPlatform) override { return Inner.BeginMaterialUpdate(Options, ShaderPlatform); }
	virtual void EndMaterialUpdate(FMaterialUpdateContext& Context) override { Inner.EndMaterialUpdate(Context); }
	virtual void AddMaterialToUpdate(FMaterialUpdateContext& Context, UMaterial& Material) override { Inner.AddMaterialToUpdate(Context, Material); }
	virtual void AddMaterialInstanceToUpdate(FMaterialUpdateContext& Context, UMaterialInstance& Instance) override { Inner.AddMaterialInstanceToUpdate(Context, Instance); }
	virtual bool IsPlayingSessionInEditor() const override { return Inner.IsPlayingSessionInEditor(); }
	virtual void ModifyMaterialGraph(UMaterial& Material) override { Inner.ModifyMaterialGraph(Material); }
	virtual void RebuildMaterialGraph(UMaterial& Material) override { Inner.RebuildMaterialGraph(Material); }
	virtual void MarkMaterialGraphPackageDirty(UMaterial& Material) override { Inner.MarkMaterialGraphPackageDirty(Material); }
	virtual void InitExpressions(UMaterial& Material) override { Inner.InitExpressions(Material); }
	virtual void RebuildMaterialInstanceEditors(UMaterial* BaseMaterial) override { Inner.RebuildMaterialInstanceEditors(BaseMaterial); }
	virtual bool CanGetReachableMaterialParameters() const override { return Inner.CanGetReachableMaterialParameters(); }
	virtual void GetReachableMaterialParameters(const UMaterial* BaseMaterial, UMaterialInstance& Instance, TArray<FMaterialParameterInfo>& OutParameters) override
	{
		Inner.GetReachableMaterialParameters(BaseMaterial, Instance, OutParameters);
	}
	virtual void OnMaterialUsageFlagsChanged(UMaterial& Material, int32 Usage) override { Inner.OnMaterialUsageFlagsChanged(Material, Usage); }
	virtual TOptional<bool> IsUserModulePackage(const UPackage* Package) const override { return Inner.IsUserModulePackage(Package); }
	virtual void FlushVirtualTextureCache() override { Inner.FlushVirtualTextureCache(); }
	virtual void PublishToRenderState(TArrayView<UMaterialInterface*> Owners) override { Inner.PublishToRenderState(Owners); }
	virtual void RedrawViewports() override { Inner.RedrawViewports(); }
	virtual void OnMaterialAggregateCycleCleared(const UMaterialAggregate& Aggregate, FName AttributeName) override { Inner.OnMaterialAggregateCycleCleared(Aggregate, AttributeName); }
	virtual void OnMeshPaintDefaultTextureCleared(const UMaterialExpressionTextureBase& Expression) override { Inner.OnMeshPaintDefaultTextureCleared(Expression); }
	virtual void OnNumericParameterDefaultChanged(UMaterialExpression& Expression, EMaterialParameterType Type, FName ParameterName, const UE::Shader::FValue& Value) override
	{
		DefaultChanges.Add({ &Expression, Type, ParameterName, Value.AsLinearColor() });
		Inner.OnNumericParameterDefaultChanged(Expression, Type, ParameterName, Value);
	}
	virtual void ReconstructExpressionGraphNode(UMaterialExpression& Expression) override
	{
		ReconstructedNodes.Add(&Expression);
		Inner.ReconstructExpressionGraphNode(Expression);
	}
	virtual void RecreateExpressionGraphNode(UMaterialExpression& Expression) override { Inner.RecreateExpressionGraphNode(Expression); }
	virtual void RemapExpressionGraphPins(UMaterialExpression& Expression, TConstArrayView<int32> OldToNewPin, bool bInputPins, bool bOutputPins) override
	{
		Inner.RemapExpressionGraphPins(Expression, OldToNewPin, bInputPins, bOutputPins);
	}
	virtual void RenameCompositeGraph(UMaterialExpression& Expression, const FString& Name) override { Inner.RenameCompositeGraph(Expression, Name); }
	virtual void EditExpressionGraphNodes(UMaterial& Material, TConstArrayView<UMaterialExpression*> Expressions, TFunctionRef<void()> Edit) override { Inner.EditExpressionGraphNodes(Material, Expressions, Edit); }
	virtual void RefreshExpressionPropertyPin(UMaterialExpression& Expression, FName PropertyName) override { Inner.RefreshExpressionPropertyPin(Expression, PropertyName); }
	virtual void RefreshExpressionGraphNode(UMaterialExpression& Expression) override { Inner.RefreshExpressionGraphNode(Expression); }
	virtual void ForcePropertyWindowRebuild(UObject& Object) override { Inner.ForcePropertyWindowRebuild(Object); }
	virtual bool IsMaterialCacheExpressionNonUVDerived(const UMaterialExpression& Expression, uint64& UVChannelsUsedMask) const override
	{
		return Inner.IsMaterialCacheExpressionNonUVDerived(Expression, UVChannelsUsedMask);
	}
	virtual UTexture* GetDefaultTexture() const override { return Inner.GetDefaultTexture(); }
	virtual UTexture* GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture Kind) override { return Inner.GetMaterialExpressionDefaultTexture(Kind); }
	virtual void LoadMaterialExpressionDefaultTextures() override { Inner.LoadMaterialExpressionDefaultTextures(); }
	virtual bool TranslateMaterialToHLSLLegacy(const FTranslateMaterialParams& Params, FMaterialCompilationOutput& OutCompilationOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>& OutMaterialEnvironment, bool& bOutWasCacheHit) override
	{
		return Inner.TranslateMaterialToHLSLLegacy(Params, OutCompilationOutput, OutMaterialEnvironment, bOutWasCacheHit);
	}
	virtual void ReorderMaterialAttributeInputs(UMaterial& Material) override { Inner.ReorderMaterialAttributeInputs(Material); }
	virtual void ApplyPostPropagateFixups(UMaterial& Material) override { Inner.ApplyPostPropagateFixups(Material); }
	virtual bool FixFeatureLevelNodesForSM6(TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions) override { return Inner.FixFeatureLevelNodesForSM6(Expressions); }
	virtual bool IsRefractionPinPluggedIn(UMaterial& Material) override { return Inner.IsRefractionPinPluggedIn(Material); }
	virtual void UpdateSubstratePropertyConnectedMask(UMaterialEditorOnlyData& EditorOnly, FMaterialCachedExpressionData& CachedExpressionData) override
	{
		Inner.UpdateSubstratePropertyConnectedMask(EditorOnly, CachedExpressionData);
	}

private:
	IMaterialBuildEngineHost& Inner;
};

TEST_CASE("MaterialBuild::ParameterExpressions::Scalar and vector parameters validate names, take values and reach the engine host", "[MaterialBuild][ParameterExpressions]")
{
	// A preview material: an edit to one of its expressions doesn't go on to the material's PostEditChangeProperty.
	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	Material->bIsPreviewMaterial = true;
	UMaterialEditorOnlyData* MaterialData = Material->GetEditorOnlyData();
	REQUIRE(MaterialData);
	TArray<TObjectPtr<UMaterialExpression>>& Expressions = MaterialData->ExpressionCollection.Expressions;
	auto AddParameter = [&Material, &Expressions]<typename T>(FName Name)
	{
		T* Expression = NewObject<T>(Material.Get());
		Expression->Material = Material.Get();
		Expression->ParameterName = Name;
		Expressions.Add(Expression);
		return Expression;
	};

	// The name a parameter gets when it has none.
	const FName DefaultName(TEXT("Param"));

	FRecordingEngineHost Host(GetEngineHost());
	SetEngineHost(&Host);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	SECTION("A new parameter has the default name; a vector has its channel outputs")
	{
		UMaterialExpressionScalarParameter* Scalar = NewObject<UMaterialExpressionScalarParameter>(Material.Get());
		CHECK(Scalar->ParameterName == DefaultName);
		CHECK(Scalar->bIsParameterExpression);
		CHECK(Scalar->bCollapsed);
		CHECK(Scalar->CanRenameNode());
		CHECK(Scalar->HasAParameterName());
		CHECK(Scalar->IsAllowedIn(Material.Get()));
		CHECK_FALSE(GetDefault<UMaterialExpressionParameter>()->IsAllowedIn(Material.Get()));

		UMaterialExpressionVectorParameter* Vector = NewObject<UMaterialExpressionVectorParameter>(Material.Get());
		CHECK_FALSE(Vector->bCollapsed);
		CHECK(Vector->bShowOutputNameOnPin);
		REQUIRE(Vector->Outputs.Num() == 6);
		const TCHAR* Names[] = { TEXT("RGB"), TEXT("R"), TEXT("G"), TEXT("B"), TEXT("A"), TEXT("RGBA") };
		const int32 Masks[][4] = { { 1, 1, 1, 0 }, { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 }, { 1, 1, 1, 1 } };
		for (int32 Index = 0; Index < 6; ++Index)
		{
			INFO("Output " << Index);
			const FExpressionOutput& Output = Vector->Outputs[Index];
			CHECK(Output.OutputName == FName(Names[Index]));
			CHECK(Output.Mask == 1);
			CHECK(Output.MaskR == Masks[Index][0]);
			CHECK(Output.MaskG == Masks[Index][1]);
			CHECK(Output.MaskB == Masks[Index][2]);
			CHECK(Output.MaskA == Masks[Index][3]);
		}

		// An edit to the channel names renames the channel outputs, and gives them their letters again once the names are cleared.
		const FName ChannelNamesProperty = GET_MEMBER_NAME_CHECKED(UMaterialExpressionVectorParameter, ChannelNames);
		Vector->ChannelNames.R = INVTEXT("Red");
		Vector->ChannelNames.G = INVTEXT("Green");
		Vector->ChannelNames.B = INVTEXT("Blue");
		Vector->ChannelNames.A = INVTEXT("Alpha");
		UE::Materials::SendPostEditChangeProperty(Vector, ChannelNamesProperty);
		CHECK(Vector->Outputs[1].OutputName == FName(TEXT("Red")));
		CHECK(Vector->Outputs[2].OutputName == FName(TEXT("Green")));
		CHECK(Vector->Outputs[3].OutputName == FName(TEXT("Blue")));
		CHECK(Vector->Outputs[4].OutputName == FName(TEXT("Alpha")));
		Vector->ChannelNames = FParameterChannelNames();
		UE::Materials::SendPostEditChangeProperty(Vector, ChannelNamesProperty);
		CHECK(Vector->Outputs[1].OutputName == FName(TEXT("R")));
		CHECK(Vector->Outputs[4].OutputName == FName(TEXT("A")));
		CHECK(Vector->Outputs[0].OutputName == FName(TEXT("RGB")));
	}

	SECTION("Without duplicates, a parameter takes the next name no parameter of its class in the material has")
	{
		const FName Foo(TEXT("Foo"));
		UMaterialExpressionScalarParameter* First = AddParameter.operator()<UMaterialExpressionScalarParameter>(Foo);
		UMaterialExpressionScalarParameter* Second = AddParameter.operator()<UMaterialExpressionScalarParameter>(Foo);
		UMaterialExpressionScalarParameter* Third = AddParameter.operator()<UMaterialExpressionScalarParameter>(Foo);
		UMaterialExpressionVectorParameter* Vector = AddParameter.operator()<UMaterialExpressionVectorParameter>(Foo);
		// Empty slots and expressions that aren't parameters are passed over.
		Expressions.Add(nullptr);
		Expressions.Add(NewObject<UMaterialExpressionConstant>(Material.Get()));

		Second->ValidateParameterName(false);
		CHECK(Second->ParameterName == FName(TEXT("Foo"), 2));
		Third->ValidateParameterName(false);
		CHECK(Third->ParameterName == FName(TEXT("Foo"), 3));
		First->ValidateParameterName(false);
		CHECK(First->ParameterName == Foo);
		// Names are unique per class: a vector may share a scalar's name.
		Vector->ValidateParameterName(false);
		CHECK(Vector->ParameterName == Foo);

		// No name stands for the default name, numbered past a parameter that has it.
		UMaterialExpressionScalarParameter* Default = AddParameter.operator()<UMaterialExpressionScalarParameter>(DefaultName);
		UMaterialExpressionScalarParameter* Unnamed = AddParameter.operator()<UMaterialExpressionScalarParameter>(NAME_None);
		Unnamed->ValidateParameterName(false);
		CHECK(Unnamed->ParameterName == FName(DefaultName, 2));
		CHECK(Default->ParameterName == DefaultName);

		// A channel mask named like a vector, or an atlas position named like a scalar, is renamed.
		UMaterialBuildTestChannelMaskParameter* Mask = AddParameter.operator()<UMaterialBuildTestChannelMaskParameter>(Foo);
		Mask->ValidateParameterName(false);
		CHECK(Mask->ParameterName == FName(TEXT("Foo"), 2));
		// The collision test compares the other scalar's name with the atlas position's name before renumbering, so the
		// numbered scalars don't collide: the atlas position ends up with the same name as the second scalar.
		UMaterialBuildTestAtlasPositionParameter* Atlas = AddParameter.operator()<UMaterialBuildTestAtlasPositionParameter>(Foo);
		Atlas->ValidateParameterName(false);
		CHECK(Atlas->ParameterName == FName(TEXT("Foo"), 2));
		CHECK(Second->ParameterName == FName(TEXT("Foo"), 2));

		// A function's parameters keep their names: only an owning material's are checked.
		UMaterialFunction* Function = NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient);
		TStrongObjectPtr<UMaterialFunction> KeepFunction(Function);
		UMaterialFunctionEditorOnlyData* FunctionData = Function->GetEditorOnlyData();
		REQUIRE(FunctionData);
		for (int32 Index = 0; Index < 2; ++Index)
		{
			UMaterialExpressionScalarParameter* InFunction = NewObject<UMaterialExpressionScalarParameter>(Function);
			InFunction->Function = Function;
			InFunction->ParameterName = Foo;
			FunctionData->ExpressionCollection.AddExpression(InFunction);
		}
		UMaterialBuildTestAtlasPositionParameter* AtlasInFunction = NewObject<UMaterialBuildTestAtlasPositionParameter>(Function);
		AtlasInFunction->Function = Function;
		AtlasInFunction->ParameterName = Foo;
		FunctionData->ExpressionCollection.AddExpression(AtlasInFunction);
		Cast<UMaterialExpressionScalarParameter>(FunctionData->ExpressionCollection.Expressions[1])->ValidateParameterName(false);
		AtlasInFunction->ValidateParameterName(true);
		CHECK(FunctionData->ExpressionCollection.Expressions[1]->GetParameterName() == Foo);
		CHECK(AtlasInFunction->ParameterName == Foo);

		// Without an owning material, the name stays.
		UMaterialExpressionScalarParameter* Loose = NewObject<UMaterialExpressionScalarParameter>(GetTransientPackage());
		Loose->ParameterName = NAME_None;
		Loose->ValidateParameterName(false);
		CHECK(Loose->ParameterName == NAME_None);
		ValidateParameterNameInternal(Loose, nullptr, false);
		CHECK(Loose->ParameterName == NAME_None);
	}

	SECTION("With duplicates, a parameter keeps a shared name and takes the value of the one of its class that has it")
	{
		const FName Shared(TEXT("Shared"));
		UMaterialExpressionScalarParameter* Existing = AddParameter.operator()<UMaterialExpressionScalarParameter>(Shared);
		Existing->DefaultValue = 0.25f;
		UMaterialExpressionVectorParameter* ExistingVector = AddParameter.operator()<UMaterialExpressionVectorParameter>(Shared);
		ExistingVector->DefaultValue = FLinearColor(0.1f, 0.2f, 0.3f, 0.4f);
		Expressions.Add(nullptr);
		Expressions.Add(NewObject<UMaterialExpressionConstant>(Material.Get()));
		Material->UpdateCachedExpressionData();

		UMaterialExpressionScalarParameter* Added = AddParameter.operator()<UMaterialExpressionScalarParameter>(Shared);
		Added->ValidateParameterName(true);
		CHECK(Added->ParameterName == Shared);
		CHECK(Added->DefaultValue == 0.25f);
		REQUIRE(Host.DefaultChanges.Num() == 1);
		CHECK(Host.DefaultChanges[0].Expression == Added);
		CHECK(Host.DefaultChanges[0].Type == EMaterialParameterType::Scalar);
		CHECK(Host.DefaultChanges[0].ParameterName == Shared);
		CHECK(Host.DefaultChanges[0].Value.R == 0.25f);

		UMaterialExpressionVectorParameter* AddedVector = AddParameter.operator()<UMaterialExpressionVectorParameter>(Shared);
		AddedVector->ValidateParameterName(true);
		CHECK(AddedVector->ParameterName == Shared);
		CHECK(AddedVector->DefaultValue == FLinearColor(0.1f, 0.2f, 0.3f, 0.4f));
		REQUIRE(Host.DefaultChanges.Num() == 2);
		CHECK(Host.DefaultChanges[1].Type == EMaterialParameterType::Vector);
		CHECK(Host.DefaultChanges[1].Value == FLinearColor(0.1f, 0.2f, 0.3f, 0.4f));

		// A name no parameter has is kept, with the value the parameter has.
		UMaterialExpressionScalarParameter* Alone = AddParameter.operator()<UMaterialExpressionScalarParameter>(TEXT("Alone"));
		Alone->DefaultValue = 0.5f;
		Alone->ValidateParameterName(true);
		CHECK(Alone->ParameterName == FName(TEXT("Alone")));
		CHECK(Alone->DefaultValue == 0.5f);
		CHECK(Host.DefaultChanges.Num() == 2);

		// A parameter of its class with the name but no value in the material's cached data gives none.
		UMaterialExpressionScalarParameter* Uncached = AddParameter.operator()<UMaterialExpressionScalarParameter>(TEXT("Uncached"));
		Uncached->DefaultValue = 0.75f;
		UMaterialExpressionScalarParameter* AfterUncached = AddParameter.operator()<UMaterialExpressionScalarParameter>(TEXT("Uncached"));
		AfterUncached->ValidateParameterName(true);
		CHECK(AfterUncached->ParameterName == FName(TEXT("Uncached")));
		CHECK(AfterUncached->DefaultValue == 0.0f);
		CHECK(Host.DefaultChanges.Num() == 2);

		// A channel mask or atlas position sharing the name of a parameter of the other use is renamed even with duplicates.
		UMaterialBuildTestChannelMaskParameter* Mask = AddParameter.operator()<UMaterialBuildTestChannelMaskParameter>(Shared);
		Mask->ValidateParameterName(true);
		CHECK(Mask->ParameterName == FName(TEXT("Shared"), 2));
		UMaterialBuildTestAtlasPositionParameter* Atlas = AddParameter.operator()<UMaterialBuildTestAtlasPositionParameter>(Shared);
		Atlas->ValidateParameterName(true);
		CHECK(Atlas->ParameterName == FName(TEXT("Shared"), 2));
	}

	SECTION("A parameter's name is its editable name and what search queries match")
	{
		UMaterialExpressionScalarParameter* Scalar = AddParameter.operator()<UMaterialExpressionScalarParameter>(TEXT("Roughness"));
		CHECK(Scalar->GetEditableName() == TEXT("Roughness"));
		Scalar->SetEditableName(TEXT("Metallic"));
		CHECK(Scalar->ParameterName == FName(TEXT("Metallic")));
		CHECK(Scalar->GetParameterName() == FName(TEXT("Metallic")));
		CHECK(Scalar->MatchesSearchQuery(TEXT("Metal")));
		CHECK_FALSE(Scalar->MatchesSearchQuery(TEXT("NoParameterHasThisText")));
		Scalar->SetParameterName(TEXT("Specular"));
		CHECK(Scalar->GetEditableName() == TEXT("Specular"));
	}

	SECTION("A scalar sets its value by name, telling the engine host only when asked")
	{
		UMaterialExpressionScalarParameter* Scalar = NewObject<UMaterialExpressionScalarParameter>(GetTransientPackage());
		Scalar->ParameterName = TEXT("Value");
		const EMaterialExpressionSetParameterValueFlags Send = EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty;

		const FName Value(TEXT("Value"));
		const FName Other(TEXT("Other"));
		CHECK_FALSE(Scalar->SetParameterValue(Other, FMaterialParameterMetadata(1.0f), Send));
		CHECK(Scalar->DefaultValue == 0.0f);
		CHECK(Scalar->SetParameterValue(Value, FMaterialParameterMetadata(1.0f), EMaterialExpressionSetParameterValueFlags::None));
		CHECK(Scalar->DefaultValue == 1.0f);
		CHECK(Host.DefaultChanges.IsEmpty());
		CHECK(Scalar->SetParameterValue(Value, FMaterialParameterMetadata(1.0f), Send));
		CHECK(Host.DefaultChanges.IsEmpty());
		CHECK(Scalar->SetParameterValue(Value, FMaterialParameterMetadata(2.0f), Send));
		REQUIRE(Host.DefaultChanges.Num() == 1);
		CHECK(Host.DefaultChanges[0].Value.R == 2.0f);

		// Metadata of another type is refused; group and sort priority come along only when asked.
		FMaterialParameterMetadata Meta;
		Meta.Value = FLinearColor::Red;
		CHECK_FALSE(Scalar->SetParameterValue(Value, Meta, EMaterialExpressionSetParameterValueFlags::None));
		CHECK(Scalar->DefaultValue == 2.0f);
		Meta.Value = 3.0f;
		Meta.Group = TEXT("Group");
		Meta.SortPriority = 7;
		CHECK(Scalar->SetParameterValue(Value, Meta, EMaterialExpressionSetParameterValueFlags::None));
		CHECK(Scalar->DefaultValue == 3.0f);
		CHECK(Scalar->Group == NAME_None);
		CHECK(Scalar->SortPriority == GetDefault<UMaterialExpressionScalarParameter>()->SortPriority);
		CHECK(Scalar->SetParameterValue(Value, Meta, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority));
		CHECK(Scalar->Group == FName(TEXT("Group")));
		CHECK(Scalar->SortPriority == 7);

		// Another name changes nothing, group and sort priority included.
		Meta.Value = 4.0f;
		Meta.Group = TEXT("OtherGroup");
		Meta.SortPriority = 9;
		CHECK_FALSE(Scalar->SetParameterValue(Other, Meta, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority));
		CHECK(Scalar->DefaultValue == 3.0f);
		CHECK(Scalar->Group == FName(TEXT("Group")));
		CHECK(Scalar->SortPriority == 7);
	}

	SECTION("A vector sets its value by name, telling the engine host only when asked")
	{
		UMaterialExpressionVectorParameter* Vector = NewObject<UMaterialExpressionVectorParameter>(GetTransientPackage());
		Vector->ParameterName = TEXT("Color");
		const EMaterialExpressionSetParameterValueFlags Send = EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty;

		CHECK_FALSE(Vector->SetParameterValue(TEXT("Other"), FLinearColor::Red, Send));
		CHECK(Vector->SetParameterValue(TEXT("Color"), FLinearColor::Red));
		CHECK(Vector->DefaultValue == FLinearColor::Red);
		CHECK(Vector->SetParameterValue(TEXT("Color"), FLinearColor::Red, Send));
		CHECK(Host.DefaultChanges.IsEmpty());
		CHECK(Vector->SetParameterValue(TEXT("Color"), FLinearColor::Green, Send));
		REQUIRE(Host.DefaultChanges.Num() == 1);
		CHECK(Host.DefaultChanges[0].Type == EMaterialParameterType::Vector);
		CHECK(Host.DefaultChanges[0].Value == FLinearColor::Green);

		FMaterialParameterMetadata Meta;
		Meta.Value = 1.0f;
		CHECK_FALSE(Vector->SetParameterValue(FName(TEXT("Color")), Meta, EMaterialExpressionSetParameterValueFlags::None));
		CHECK(Vector->DefaultValue == FLinearColor::Green);
		Meta.Value = FLinearColor::Blue;
		Meta.Group = TEXT("Group");
		Meta.SortPriority = 5;
		CHECK(Vector->SetParameterValue(FName(TEXT("Color")), Meta, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority));
		CHECK(Vector->DefaultValue == FLinearColor::Blue);
		CHECK(Vector->Group == FName(TEXT("Group")));
		CHECK(Vector->SortPriority == 5);
	}

	SECTION("A scalar reports its value with the bounds, enumeration or primitive data its control type uses")
	{
		UMaterialExpressionScalarParameter* Scalar = NewObject<UMaterialExpressionScalarParameter>(GetTransientPackage());
		Scalar->DefaultValue = 0.5f;
		Scalar->Desc = TEXT("Description");
		Scalar->Group = TEXT("Group");
		Scalar->SortPriority = 3;
		Scalar->ExpressionGUID = FGuid(5, 6, 7, 8);

		FMaterialParameterMetadata Meta;
		REQUIRE(Scalar->GetParameterValue(Meta));
		CHECK(Meta.Value.AsScalar() == 0.5f);
		CHECK(Meta.Description == TEXT("Description"));
		CHECK(Meta.Group == FName(TEXT("Group")));
		CHECK(Meta.SortPriority == 3);
		CHECK(Meta.ExpressionGuid == FGuid(5, 6, 7, 8));
		CHECK(Meta.PrimitiveDataIndex == INDEX_NONE);
		CHECK(Meta.ScalarMin == 0.0f);
		CHECK(Meta.ScalarEnumeration.IsNull());
		CHECK(Meta.ScalarEnumerationIndex == INDEX_NONE);

		// Numeric bounds count only when the maximum is above the minimum.
		Scalar->SliderMin = 2.0f;
		Scalar->SliderMax = 1.0f;
		FMaterialParameterMetadata Unbounded;
		Scalar->GetParameterValue(Unbounded);
		CHECK(Unbounded.ScalarMin == 0.0f);
		Scalar->SliderMax = 4.0f;
		FMaterialParameterMetadata Bounded;
		Scalar->GetParameterValue(Bounded);
		CHECK(Bounded.ScalarMin == 2.0f);
		CHECK(Bounded.ScalarMax == 4.0f);

		// Metadata reused from the previous control type gets its minimum, enumeration and enumeration index reset.
		Scalar->ControlType = EMaterialScalarParameterControlType::Enumeration;
		Scalar->Enumeration = Scalar;
		FMaterialParameterMetadata Enumerated = Bounded;
		Scalar->GetParameterValue(Enumerated);
		CHECK(Enumerated.ScalarEnumeration.Get() == Scalar);
		CHECK(Enumerated.ScalarMin == 0.0f);
		CHECK(Enumerated.ScalarEnumerationIndex == INDEX_NONE);

		Scalar->ControlType = EMaterialScalarParameterControlType::EnumerationIndex;
		Scalar->EnumerationIndex = 2;
		FMaterialParameterMetadata Indexed = Enumerated;
		Scalar->GetParameterValue(Indexed);
		CHECK(Indexed.ScalarEnumerationIndex == 2);
		CHECK(Indexed.ScalarEnumeration.IsNull());

		// Primitive data replaces the control type.
		Scalar->bUseCustomPrimitiveData = true;
		Scalar->PrimitiveDataIndex = 6;
		FMaterialParameterMetadata FromPrimitive = Indexed;
		Scalar->GetParameterValue(FromPrimitive);
		CHECK(FromPrimitive.PrimitiveDataIndex == 6);
		CHECK(FromPrimitive.ScalarEnumerationIndex == INDEX_NONE);
	}

	SECTION("A vector reports its value, channel names and primitive data")
	{
		UMaterialExpressionVectorParameter* Vector = NewObject<UMaterialExpressionVectorParameter>(GetTransientPackage());
		Vector->DefaultValue = FLinearColor(0.1f, 0.2f, 0.3f, 0.4f);
		Vector->ChannelNames.G = INVTEXT("Green");
		Vector->Group = TEXT("Group");
		Vector->PrimitiveDataIndex = 4;

		FMaterialParameterMetadata Meta;
		REQUIRE(Vector->GetParameterValue(Meta));
		CHECK(Meta.Value.AsLinearColor() == FLinearColor(0.1f, 0.2f, 0.3f, 0.4f));
		CHECK(Meta.ChannelNames.G.ToString() == TEXT("Green"));
		CHECK(Meta.Group == FName(TEXT("Group")));
		CHECK(Meta.PrimitiveDataIndex == INDEX_NONE);

		Vector->bUseCustomPrimitiveData = true;
		FMaterialParameterMetadata FromPrimitive;
		Vector->GetParameterValue(FromPrimitive);
		CHECK(FromPrimitive.PrimitiveDataIndex == 4);
	}

	SECTION("Captions show the default value or the primitive data slots, and the name")
	{
		UMaterialExpressionScalarParameter* Scalar = NewObject<UMaterialExpressionScalarParameter>(GetTransientPackage());
		Scalar->ParameterName = TEXT("Rough");
		Scalar->DefaultValue = 0.123456f;
		TArray<FString> Captions;
		Scalar->GetCaption(Captions);
		CHECK(Captions == TArray<FString>{ TEXT("Param (0.1235)"), TEXT("'Rough'") });

		Scalar->bUseCustomPrimitiveData = true;
		Scalar->PrimitiveDataIndex = 3;
		Captions.Reset();
		Scalar->GetCaption(Captions);
		CHECK(Captions == TArray<FString>{ TEXT("Index 3"), TEXT("Custom Primitive Data"), TEXT("'Rough'") });

		UMaterialExpressionVectorParameter* Vector = NewObject<UMaterialExpressionVectorParameter>(GetTransientPackage());
		Vector->ParameterName = TEXT("Tint");
		Vector->DefaultValue = FLinearColor(1.0f, 0.12345f, 0.0f, 1.0f);
		Captions.Reset();
		Vector->GetCaption(Captions);
		CHECK(Captions == TArray<FString>{ TEXT("Param (1,0.123,0,1)"), TEXT("'Tint'") });

		// The slots past the last one primitive data has show as not available.
		const int32 LastSlot = FCustomPrimitiveDataLimits::NumCustomPrimitiveDataFloats - 1;
		Vector->bUseCustomPrimitiveData = true;
		Vector->PrimitiveDataIndex = uint8(LastSlot - 1);
		Captions.Reset();
		Vector->GetCaption(Captions);
		CHECK(Captions == TArray<FString>{ FString::Printf(TEXT("Index %d, %d, N/A, N/A"), LastSlot - 1, LastSlot), TEXT("Custom Primitive Data"), TEXT("'Tint'") });
		Vector->PrimitiveDataIndex = uint8(LastSlot);
		Captions.Reset();
		Vector->GetCaption(Captions);
		REQUIRE(Captions.Num() == 3);
		CHECK(Captions[0] == FString::Printf(TEXT("Index %d, N/A, N/A, N/A"), LastSlot));
		Vector->PrimitiveDataIndex = 0;
		Captions.Reset();
		Vector->GetCaption(Captions);
		REQUIRE(Captions.Num() == 3);
		CHECK(Captions[0] == TEXT("Index 0, 1, 2, 3"));
	}

	SECTION("Edits to the default value reach the engine host; a primitive data slot is clamped; channel names rebuild the node")
	{
		UMaterialExpressionScalarParameter* Scalar = NewObject<UMaterialExpressionScalarParameter>(GetTransientPackage());
		Scalar->ParameterName = TEXT("Scalar");
		Scalar->DefaultValue = 0.75f;
		UE::Materials::SendPostEditChangeProperty(Scalar, GET_MEMBER_NAME_CHECKED(UMaterialExpressionScalarParameter, DefaultValue));
		REQUIRE(Host.DefaultChanges.Num() == 1);
		CHECK(Host.DefaultChanges[0].Expression == Scalar);
		CHECK(Host.DefaultChanges[0].Type == EMaterialParameterType::Scalar);
		CHECK(Host.DefaultChanges[0].ParameterName == FName(TEXT("Scalar")));
		CHECK(Host.DefaultChanges[0].Value.R == 0.75f);

		const int32 LastSlot = FCustomPrimitiveDataLimits::NumCustomPrimitiveDataFloats - 1;
		Scalar->PrimitiveDataIndex = 255;
		UE::Materials::SendPostEditChangeProperty(Scalar, GET_MEMBER_NAME_CHECKED(UMaterialExpressionScalarParameter, PrimitiveDataIndex));
		CHECK(Scalar->PrimitiveDataIndex == LastSlot);
		CHECK(Host.DefaultChanges.Num() == 1);

		UMaterialExpressionVectorParameter* Vector = NewObject<UMaterialExpressionVectorParameter>(GetTransientPackage());
		Vector->ParameterName = TEXT("Vector");
		Vector->DefaultValue = FLinearColor::Blue;
		UE::Materials::SendPostEditChangeProperty(Vector, GET_MEMBER_NAME_CHECKED(UMaterialExpressionVectorParameter, DefaultValue));
		REQUIRE(Host.DefaultChanges.Num() == 2);
		CHECK(Host.DefaultChanges[1].Type == EMaterialParameterType::Vector);
		CHECK(Host.DefaultChanges[1].Value == FLinearColor::Blue);

		Vector->PrimitiveDataIndex = 255;
		UE::Materials::SendPostEditChangeProperty(Vector, GET_MEMBER_NAME_CHECKED(UMaterialExpressionVectorParameter, PrimitiveDataIndex));
		CHECK(Vector->PrimitiveDataIndex == LastSlot);

		Vector->ChannelNames.R = INVTEXT("Red");
		UE::Materials::SendPostEditChangeProperty(Vector, GET_MEMBER_NAME_CHECKED(UMaterialExpressionVectorParameter, ChannelNames));
		CHECK(Vector->Outputs[1].OutputName == FName(TEXT("Red")));
		CHECK(Host.ReconstructedNodes == TArray<UMaterialExpression*>{ Vector });

		// A channel mask keeps its outputs.
		UMaterialBuildTestChannelMaskParameter* Mask = NewObject<UMaterialBuildTestChannelMaskParameter>(GetTransientPackage());
		Mask->ChannelNames.R = INVTEXT("Red");
		UE::Materials::SendPostEditChangeProperty(Mask, GET_MEMBER_NAME_CHECKED(UMaterialExpressionVectorParameter, ChannelNames));
		CHECK(Mask->Outputs[1].OutputName == FName(TEXT("R")));
		CHECK(Mask->Outputs[2].OutputName == FName(TEXT("G")));
		CHECK(Mask->Outputs[3].OutputName == FName(TEXT("B")));
		CHECK(Mask->Outputs[4].OutputName == FName(TEXT("A")));
		CHECK(Host.ReconstructedNodes.Num() == 1);

		// Other properties tell the host nothing.
		UE::Materials::SendPostEditChangeProperty(Vector, GET_MEMBER_NAME_CHECKED(UMaterialExpressionParameter, Group));
		UE::Materials::SendPostEditChangeProperty(Scalar, GET_MEMBER_NAME_CHECKED(UMaterialExpressionParameter, Group));
		CHECK(Host.DefaultChanges.Num() == 2);
		CHECK(Host.ReconstructedNodes.Num() == 1);
	}

	SECTION("Parameters are saved at their /Script/Engine paths and read back with their properties")
	{
		CHECK(UMaterialExpressionScalarParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionScalarParameter"));
		CHECK(UMaterialExpressionVectorParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionVectorParameter"));
		CHECK(UMaterialExpressionParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionParameter"));
		CHECK(StaticEnum<EMaterialScalarParameterControlType>()->GetPathName() == TEXT("/Script/Engine.EMaterialScalarParameterControlType"));

		UMaterialExpressionScalarParameter* Scalar = NewObject<UMaterialExpressionScalarParameter>(GetTransientPackage());
		Scalar->ParameterName = TEXT("Saved");
		Scalar->Group = TEXT("Group");
		Scalar->SortPriority = 9;
		Scalar->ExpressionGUID = FGuid(9, 10, 11, 12);
		Scalar->DefaultValue = 0.125f;
		Scalar->ControlType = EMaterialScalarParameterControlType::EnumerationIndex;
		Scalar->SliderMin = -1.0f;
		Scalar->SliderMax = 1.0f;
		Scalar->EnumerationIndex = 3;
		Scalar->bUseCustomPrimitiveData = true;
		Scalar->PrimitiveDataIndex = 5;
		TArray<uint8> ScalarBytes;
		FObjectWriter(Scalar, ScalarBytes);
		UMaterialExpressionScalarParameter* LoadedScalar = NewObject<UMaterialExpressionScalarParameter>(GetTransientPackage());
		FObjectReader(LoadedScalar, ScalarBytes);
		CHECK(LoadedScalar->ParameterName == FName(TEXT("Saved")));
		CHECK(LoadedScalar->Group == FName(TEXT("Group")));
		CHECK(LoadedScalar->SortPriority == 9);
		CHECK(LoadedScalar->ExpressionGUID == FGuid(9, 10, 11, 12));
		CHECK(LoadedScalar->DefaultValue == 0.125f);
		CHECK(LoadedScalar->ControlType == EMaterialScalarParameterControlType::EnumerationIndex);
		CHECK(LoadedScalar->SliderMin == -1.0f);
		CHECK(LoadedScalar->SliderMax == 1.0f);
		CHECK(LoadedScalar->EnumerationIndex == 3);
		CHECK(LoadedScalar->bUseCustomPrimitiveData);
		CHECK(LoadedScalar->PrimitiveDataIndex == 5);

		UMaterialExpressionVectorParameter* Vector = NewObject<UMaterialExpressionVectorParameter>(GetTransientPackage());
		Vector->ParameterName = TEXT("SavedVector");
		Vector->DefaultValue = FLinearColor(0.5f, 0.25f, 0.125f, 1.0f);
		Vector->ChannelNames.B = INVTEXT("Blue");
		Vector->PrimitiveDataIndex = 2;
		TArray<uint8> VectorBytes;
		FObjectWriter(Vector, VectorBytes);
		UMaterialExpressionVectorParameter* LoadedVector = NewObject<UMaterialExpressionVectorParameter>(GetTransientPackage());
		FObjectReader(LoadedVector, VectorBytes);
		CHECK(LoadedVector->ParameterName == FName(TEXT("SavedVector")));
		CHECK(LoadedVector->DefaultValue == FLinearColor(0.5f, 0.25f, 0.125f, 1.0f));
		CHECK(LoadedVector->ChannelNames.B.ToString() == TEXT("Blue"));
		CHECK(LoadedVector->PrimitiveDataIndex == 2);
	}
}

} // namespace UE::MaterialBuild::Tests::MaterialParameterExpressions

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
