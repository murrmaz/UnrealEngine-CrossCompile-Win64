// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The channel mask, double vector, curve atlas row and dynamic parameters, the color ramp and Get/SetMaterialAttributes, which a
// cooker without Engine loads and translates.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "MaterialBuildTestEngineHost.h"
#include "MaterialDomain.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialExpressionChannelMaskParameter.h"
#include "Materials/MaterialExpressionChannelMaskParameterColor.h"
#include "Materials/MaterialExpressionColorRamp.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCurveAtlasRowParameter.h"
#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionDynamicParameter.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Misc/ScopeExit.h"
#include "TestHarness.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	// Tells the expression that the whole property was set, as a script edit does.
	void SendPropertySet(UObject& Object, FName PropertyName)
	{
		FProperty* Property = Object.GetClass()->FindPropertyByName(PropertyName);
		REQUIRE(Property);
		FPropertyChangedEvent Event(Property, EPropertyChangeType::ValueSet);
		Object.PostEditChangeProperty(Event);
	}
}

// Catches a class or enum that lost its /Script/Engine path in the move, which saved materials name it by.
TEST_CASE("MaterialBuild::ParameterAttributes::The classes keep their Engine paths", "[MaterialBuild][ParameterAttributes]")
{
	CHECK(UMaterialExpressionChannelMaskParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionChannelMaskParameter"));
	CHECK(UMaterialExpressionColorRamp::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionColorRamp"));
	CHECK(UMaterialExpressionCurveAtlasRowParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionCurveAtlasRowParameter"));
	CHECK(UMaterialExpressionDoubleVectorParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionDoubleVectorParameter"));
	CHECK(UMaterialExpressionDynamicParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionDynamicParameter"));
	CHECK(UMaterialExpressionGetMaterialAttributes::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionGetMaterialAttributes"));
	CHECK(UMaterialExpressionSetMaterialAttributes::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSetMaterialAttributes"));

	const FEnumProperty* MaskEnumProperty = CastField<FEnumProperty>(UMaterialExpressionChannelMaskParameter::StaticClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialExpressionChannelMaskParameter, MaskChannel)));
	const FByteProperty* MaskByteProperty = CastField<FByteProperty>(UMaterialExpressionChannelMaskParameter::StaticClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialExpressionChannelMaskParameter, MaskChannel)));
	const UEnum* MaskEnum = MaskEnumProperty ? MaskEnumProperty->GetEnum() : MaskByteProperty ? MaskByteProperty->Enum.Get() : nullptr;
	REQUIRE(MaskEnum != nullptr);
	CHECK(MaskEnum->GetPathName() == TEXT("/Script/Engine.EChannelMaskParameterColor"));
}

// Catches an edit of the attribute list that leaves connections on the wrong attribute, or that tells the graph to move the pins
// of the other side of the node.
TEST_CASE("MaterialBuild::ParameterAttributes::The pins of Get and SetMaterialAttributes follow their attributes", "[MaterialBuild][ParameterAttributes]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	// An edit to an expression of a preview material doesn't go on to the material's PostEditChangeProperty.
	Material->bIsPreviewMaterial = true;
	UMaterialEditorOnlyData& Inputs = *Material->GetEditorOnlyData();

	FRecordingHost Host;
	SetEngineHost(&Host);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	const FGuid RoughnessID = FMaterialAttributeDefinitions::GetID(MP_Roughness);
	const FGuid SpecularID = FMaterialAttributeDefinitions::GetID(MP_Specular);

	SECTION("Get")
	{
		UMaterialExpressionGetMaterialAttributes* Get = AddExpression<UMaterialExpressionGetMaterialAttributes>(*Material);
		const int32 BaseColorOutput = Get->CreateOrGetOutputAttribute(MP_BaseColor);
		const int32 RoughnessOutput = Get->CreateOrGetOutputAttribute(MP_Roughness);
		REQUIRE(BaseColorOutput == 1);
		REQUIRE(RoughnessOutput == 2);
		CHECK(Get->CreateOrGetOutputAttribute(MP_BaseColor) == BaseColorOutput);
		Inputs.BaseColor.Connect(BaseColorOutput, Get);
		Inputs.Roughness.Connect(RoughnessOutput, Get);

		// Base color goes, and specular is added in front of roughness.
		Get->PreEditChange(nullptr);
		Get->AttributeGetTypes = { SpecularID, RoughnessID };
		SendPropertySet(*Get, GET_MEMBER_NAME_CHECKED(UMaterialExpressionGetMaterialAttributes, AttributeGetTypes));

		REQUIRE(Get->Outputs.Num() == 3);
		CHECK(Get->Outputs[1].OutputName == FName(TEXT("Specular")));
		CHECK(Get->Outputs[2].OutputName == FName(TEXT("Roughness")));
		CHECK(Inputs.BaseColor.Expression == nullptr);
		CHECK(Inputs.Roughness.Expression == Get);
		CHECK(Inputs.Roughness.OutputIndex == 2);

		REQUIRE(Host.PinRemaps.Num() == 1);
		CHECK(Host.PinRemaps[0].OldToNewPin == TArray<int32>{ 0, INDEX_NONE, 2 });
		CHECK_FALSE(Host.PinRemaps[0].bInputPins);
		CHECK(Host.PinRemaps[0].bOutputPins);
	}

	SECTION("Get, with an attribute removed in front of another")
	{
		UMaterialExpressionGetMaterialAttributes* Get = AddExpression<UMaterialExpressionGetMaterialAttributes>(*Material);
		Get->CreateOrGetOutputAttribute(MP_BaseColor);
		Inputs.Roughness.Connect(Get->CreateOrGetOutputAttribute(MP_Roughness), Get);

		Get->PreEditChange(nullptr);
		Get->AttributeGetTypes = { RoughnessID };
		SendPropertySet(*Get, GET_MEMBER_NAME_CHECKED(UMaterialExpressionGetMaterialAttributes, AttributeGetTypes));

		// The material input still reads roughness, now from output 1.
		CHECK(Inputs.Roughness.Expression == Get);
		CHECK(Inputs.Roughness.OutputIndex == 1);
	}

	SECTION("Set")
	{
		UMaterialExpressionSetMaterialAttributes* Set = AddExpression<UMaterialExpressionSetMaterialAttributes>(*Material);
		UMaterialExpressionConstant3Vector* Color = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
		UMaterialExpressionConstant* Roughness = AddExpression<UMaterialExpressionConstant>(*Material);
		REQUIRE(Set->ConnectInputAttribute(MP_BaseColor, Color));
		REQUIRE(Set->ConnectInputAttribute(MP_Roughness, Roughness));

		Set->PreEditChange(nullptr);
		Set->AttributeSetTypes = { RoughnessID };
		SendPropertySet(*Set, GET_MEMBER_NAME_CHECKED(UMaterialExpressionSetMaterialAttributes, AttributeSetTypes));

		REQUIRE(Set->Inputs.Num() == 2);
		CHECK(Set->Inputs[1].InputName == FName(TEXT("Roughness")));
		CHECK(Set->Inputs[1].Expression == Roughness);

		REQUIRE(Host.PinRemaps.Num() == 1);
		CHECK(Host.PinRemaps[0].OldToNewPin == TArray<int32>{ 0, INDEX_NONE, 1 });
		CHECK(Host.PinRemaps[0].bInputPins);
		CHECK_FALSE(Host.PinRemaps[0].bOutputPins);
	}
}

// Catches an attribute pin that shows the plain name, or another domain's name, for a material that renames the attribute.
TEST_CASE("MaterialBuild::ParameterAttributes::Attribute names follow the material's domain", "[MaterialBuild][ParameterAttributes]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const auto NameOf = [&Material](EMaterialProperty Property)
	{
		const FString ByProperty = FMaterialAttributeDefinitions::GetDisplayNameForMaterial(Property, Material.Get()).ToString();
		CHECK(FMaterialAttributeDefinitions::GetDisplayNameForMaterial(FMaterialAttributeDefinitions::GetID(Property), Material.Get()).ToString() == ByProperty);
		return ByProperty;
	};

	CHECK(NameOf(MP_BaseColor) == TEXT("Base Color"));
	CHECK(NameOf(MP_EmissiveColor) == TEXT("Emissive Color"));
	Material->MaterialDomain = MD_Volume;
	CHECK(NameOf(MP_BaseColor) == TEXT("Albedo"));
	CHECK(NameOf(MP_SubsurfaceColor) == TEXT("Extinction"));
	Material->MaterialDomain = MD_UI;
	CHECK(NameOf(MP_EmissiveColor) == TEXT("Final Color"));

	// Without a material, the attribute has its own name.
	CHECK(FMaterialAttributeDefinitions::GetDisplayNameForMaterial(MP_BaseColor, nullptr).ToString() == TEXT("BaseColor"));
}

// Catches an edit of the curve or the atlas that keeps the old row, or whose new row doesn't reach the node's value pin.
TEST_CASE("MaterialBuild::ParameterAttributes::The curve atlas row follows its curve", "[MaterialBuild][ParameterAttributes]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->bIsPreviewMaterial = true;
	const TStrongObjectPtr<UCurveLinearColorAtlas> Atlas(NewObject<UCurveLinearColorAtlas>(GetTransientPackage(), NAME_None, RF_Transient));
	UCurveLinearColor* First = NewObject<UCurveLinearColor>(Atlas.Get());
	UCurveLinearColor* Second = NewObject<UCurveLinearColor>(Atlas.Get());
	Atlas->GetGradientCurves() = { First, Second };

	FRecordingHost Host;
	SetEngineHost(&Host);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	UMaterialExpressionCurveAtlasRowParameter* Row = AddExpression<UMaterialExpressionCurveAtlasRowParameter>(*Material);
	Row->Atlas = Atlas.Get();
	Row->Curve = Second;
	SendPropertySet(*Row, GET_MEMBER_NAME_CHECKED(UMaterialExpressionCurveAtlasRowParameter, Curve));
	CHECK(Row->DefaultValue == 1.0f);
	REQUIRE(Host.RefreshedPropertyPins.Num() == 1);
	CHECK(Host.RefreshedPropertyPins[0] == GET_MEMBER_NAME_CHECKED(UMaterialExpressionScalarParameter, DefaultValue));

	// A curve that isn't in the atlas falls back to row 0.
	Row->Curve = NewObject<UCurveLinearColor>(Atlas.Get());
	SendPropertySet(*Row, GET_MEMBER_NAME_CHECKED(UMaterialExpressionCurveAtlasRowParameter, Curve));
	CHECK(Row->DefaultValue == 0.0f);
	CHECK(Host.RefreshedPropertyPins.Num() == 2);

	// Other edits leave the value pin alone.
	SendPropertySet(*Row, GET_MEMBER_NAME_CHECKED(UMaterialExpressionParameter, Group));
	CHECK(Host.RefreshedPropertyPins.Num() == 2);
}

// Catches a new ramp that starts without its white to black curve, and a curve edit that doesn't reach the material editor.
TEST_CASE("MaterialBuild::ParameterAttributes::The color ramp starts from white to black and refreshes its node", "[MaterialBuild][ParameterAttributes]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionColorRamp* Ramp = AddExpression<UMaterialExpressionColorRamp>(*Material);
	REQUIRE(Ramp->ColorCurve != nullptr);
	CHECK(Ramp->ColorCurve->GetLinearColorValue(0.0f) == FLinearColor::White);
	CHECK(Ramp->ColorCurve->GetLinearColorValue(1.0f) == FLinearColor::Black);

	FRecordingHost Host;
	SetEngineHost(&Host);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };
	Ramp->HandleCurvePropertyChanged(Ramp->ColorCurve, EPropertyChangeType::ValueSet);
	CHECK(Host.NumRefreshedNodes == 1);
	Ramp->Material = nullptr;
	Ramp->HandleCurvePropertyChanged(Ramp->ColorCurve, EPropertyChangeType::ValueSet);
	CHECK(Host.NumRefreshedNodes == 1);
}

// Catches an expression whose translation is lost, or reads the wrong value, when no Engine is there.
TEST_CASE("MaterialBuild::ParameterAttributes::The expressions translate without Engine", "[MaterialBuild][ParameterAttributes]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialEditorOnlyData& Inputs = *Material->GetEditorOnlyData();

	SECTION("GetMaterialAttributes reads the attribute that SetMaterialAttributes set")
	{
		UMaterialExpressionConstant* Specular = AddExpression<UMaterialExpressionConstant>(*Material);
		Specular->R = 0.125f;
		UMaterialExpressionConstant* Roughness = AddExpression<UMaterialExpressionConstant>(*Material);
		Roughness->R = 0.375f;
		UMaterialExpressionSetMaterialAttributes* Set = AddExpression<UMaterialExpressionSetMaterialAttributes>(*Material);
		REQUIRE(Set->ConnectInputAttribute(MP_Specular, Specular));
		REQUIRE(Set->ConnectInputAttribute(MP_Roughness, Roughness));
		UMaterialExpressionGetMaterialAttributes* Get = AddExpression<UMaterialExpressionGetMaterialAttributes>(*Material);
		Get->MaterialAttributes.Connect(0, Set);
		Inputs.Roughness.Connect(Get->CreateOrGetOutputAttribute(MP_Roughness), Get);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		INFO(TCHAR_TO_UTF8(*Translation.GetPixelInput(TEXT("Roughness"))));
		CHECK(Translation.GetPixelInput(TEXT("Roughness")).Contains(TEXT("0.375")));
	}

	SECTION("A color ramp with a constant input is its curve's value")
	{
		UMaterialExpressionColorRamp* Ramp = AddExpression<UMaterialExpressionColorRamp>(*Material);
		Ramp->ConstInput = 0.421875f;
		Inputs.EmissiveColor.Connect(0, Ramp);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		// The material input is a local, so look for the value in the source.
		CHECK(Translation.MaterialSource.Contains(TEXT("0.578125")));
	}

	SECTION("A dynamic parameter reads the particle's parameter with its default")
	{
		UMaterialExpressionDynamicParameter* Dynamic = AddExpression<UMaterialExpressionDynamicParameter>(*Material);
		Dynamic->DefaultValue = FLinearColor(0.125f, 0.25f, 0.5f, 0.75f);
		Dynamic->ParameterIndex = 2;
		Inputs.EmissiveColor.Connect(4, Dynamic);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		// Compare the default and the index without the number format.
		const int32 Start = Translation.MaterialSource.Find(TEXT("GetDynamicParameter(Parameters.Particle, MaterialFloat4("), ESearchCase::CaseSensitive);
		REQUIRE(Start != INDEX_NONE);
		const FString Call = Translation.MaterialSource.Mid(Start, Translation.MaterialSource.Find(TEXT(";"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start) - Start);
		INFO(TCHAR_TO_UTF8(*Call));
		CHECK(Call.MatchesWildcard(TEXT("*MaterialFloat4(0.125*, 0.25*, 0.5*, 0.75*), 2)*")));
	}

	SECTION("A channel mask and a double vector translate as parameters")
	{
		UMaterialExpressionConstant3Vector* Color = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
		// The mask of black is a constant, which reads no parameter.
		Color->Constant = FLinearColor(0.125f, 0.25f, 0.5f);
		UMaterialExpressionChannelMaskParameter* Mask = AddExpression<UMaterialExpressionChannelMaskParameter>(*Material);
		Mask->ParameterName = TEXT("Mask");
		Mask->Input.Connect(0, Color);
		Inputs.Roughness.Connect(0, Mask);
		UMaterialExpressionDoubleVectorParameter* DoubleVector = AddExpression<UMaterialExpressionDoubleVectorParameter>(*Material);
		DoubleVector->ParameterName = TEXT("Wide");
		Inputs.EmissiveColor.Connect(0, DoubleVector);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		const auto HasParameter = [&Translation](const TCHAR* Name, EMaterialParameterType Type)
		{
			return Translation.UniformTable.NumericParameters.ContainsByPredicate([Name, Type](const FMaterialNumericParameterInfo& Parameter)
			{
				return Parameter.ParameterType == Type && Parameter.ParameterInfo.GetName() == FName(Name);
			});
		};
		CHECK(HasParameter(TEXT("Mask"), EMaterialParameterType::Vector));
		CHECK(HasParameter(TEXT("Wide"), EMaterialParameterType::DoubleVector));
	}

	SECTION("A curve atlas row without an atlas reports it")
	{
		Inputs.EmissiveColor.Connect(0, AddExpression<UMaterialExpressionCurveAtlasRowParameter>(*Material));
		const FTranslation Translation = Translate(*Material);
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(TEXT("The curve and atlas are not currently set.")));
	}
}

// Catches a material that cooks without Engine and silently loses what a Set Material Attributes node sets: the refraction of an
// old material, which the load turns off when it finds no refraction pin, or a custom output, which the translator skips.
TEST_CASE("MaterialBuild::ParameterAttributes::Without Engine, SetMaterialAttributes loses no attribute silently", "[MaterialBuild][ParameterAttributes]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->bUseMaterialAttributes = true;
	UMaterialExpressionConstant3Vector* Value = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
	UMaterialExpressionSetMaterialAttributes* Set = AddExpression<UMaterialExpressionSetMaterialAttributes>(*Material);
	Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, Set);

	SECTION("Refraction")
	{
		REQUIRE(Set->ConnectInputAttribute(MP_BaseColor, Value));
		CHECK_FALSE(GetEngineHost().IsRefractionPinPluggedIn(*Material));
		REQUIRE(Set->ConnectInputAttribute(MP_Refraction, Value));
		CHECK(GetEngineHost().IsRefractionPinPluggedIn(*Material));
	}

	SECTION("Custom output")
	{
		Set->AttributeSetTypes.Add(FMaterialAttributeDefinitions::GetCustomAttributeID(TEXT("BentNormal")));
		Set->Inputs.AddDefaulted_GetRef().Connect(0, Value);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(TEXT("The custom output attribute BentNormal is unavailable without Engine.")));
	}
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
