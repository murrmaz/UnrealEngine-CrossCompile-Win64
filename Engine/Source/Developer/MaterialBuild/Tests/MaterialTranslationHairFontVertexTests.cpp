// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The hair, font and vertex attribute expressions, which a cooker without Engine loads and translates. Each case translates a material with the new translator, or reads what the expression reports to the editor.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Engine/Font.h"
#include "Engine/Texture2D.h"
#include "MaterialBuildTestEngineHost.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionFontSample.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionFontSignedDistance.h"
#include "Materials/MaterialExpressionHairAttributes.h"
#include "Materials/MaterialExpressionHairColor.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionVertexTangentWS.h"
#include "Misc/ScopeExit.h"
#include "TestHarness.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	FString HFVCaption(UMaterialExpression* Expression)
	{
		TArray<FString> Captions;
		Expression->GetCaption(Captions);
		return FString::Join(Captions, TEXT("|"));
	}

	// The translation of a material whose base color reads output OutputIndex of Expression.
	FTranslation HFVTranslateBaseColor(UMaterial& Material, UMaterialExpression* Expression, int32 OutputIndex = 0)
	{
		Material.GetEditorOnlyData()->BaseColor.Connect(OutputIndex, Expression);
		return Translate(Material);
	}

	int32 HFVCountOf(const FString& Source, const TCHAR* Text)
	{
		int32 Count = 0;
		for (int32 Index = Source.Find(Text, ESearchCase::CaseSensitive); Index != INDEX_NONE; Index = Source.Find(Text, ESearchCase::CaseSensitive, ESearchDir::FromStart, Index + 1))
		{
			++Count;
		}
		return Count;
	}

	// Whether the material source of the translation has more of Text than a material whose base color is a constant, since the
	// source holds the material template and its functions too.
	bool HFVAddsToSource(const FTranslation& Translation, const TCHAR* Text)
	{
		const TStrongObjectPtr<UMaterial> Baseline = NewMaterial();
		const FTranslation BaselineTranslation = HFVTranslateBaseColor(*Baseline, AddExpression<UMaterialExpressionConstant3Vector>(*Baseline));
		REQUIRE(BaselineTranslation.bSucceeded);
		return HFVCountOf(Translation.MaterialSource, Text) > HFVCountOf(BaselineTranslation.MaterialSource, Text);
	}

	// An offline cached font whose only page is a color texture.
	TStrongObjectPtr<UFont> HFVNewFont(UTexture2D* Page)
	{
		TStrongObjectPtr<UFont> Font(NewObject<UFont>(GetTransientPackage(), NAME_None, RF_Transient));
		Font->FontCacheType = EFontCacheType::Offline;
		Font->Textures.Add(Page);
		return Font;
	}
}

// Saved materials and config name the classes by their /Script/Engine paths.
TEST_CASE("MaterialBuild::HairFontVertexExpressions::The classes keep their Engine paths", "[MaterialBuild][HairFontVertexExpressions]")
{
	CHECK(UMaterialExpressionFontSample::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionFontSample"));
	CHECK(UMaterialExpressionFontSampleParameter::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionFontSampleParameter"));
	CHECK(UMaterialExpressionFontSignedDistance::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionFontSignedDistance"));
	CHECK(UMaterialExpressionHairAttributes::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionHairAttributes"));
	CHECK(UMaterialExpressionHairColor::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionHairColor"));
	CHECK(UMaterialExpressionVertexColor::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionVertexColor"));
	CHECK(UMaterialExpressionVertexNormalWS::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionVertexNormalWS"));
	CHECK(UMaterialExpressionVertexTangentWS::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionVertexTangentWS"));
}

TEST_CASE("MaterialBuild::HairFontVertexExpressions::The vertex expressions", "[MaterialBuild][HairFontVertexExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionVertexColor* Color = AddExpression<UMaterialExpressionVertexColor>(*Material);
	CHECK(HFVCaption(Color) == TEXT("Vertex Color"));
	CHECK(Color->GetKeywords().ToString() == TEXT("vertex color"));
	CHECK(Color->bShowOutputNameOnPin);
	REQUIRE(Color->Outputs.Num() == 5);
	// The outputs are RGB, then R, G, B and A, without names until the channels are named.
	const int32 ColorMasks[5][5] = { { 1, 1, 1, 1, 0 }, { 1, 1, 0, 0, 0 }, { 1, 0, 1, 0, 0 }, { 1, 0, 0, 1, 0 }, { 1, 0, 0, 0, 1 } };
	for (int32 Index = 0; Index < 5; ++Index)
	{
		const FExpressionOutput& Output = Color->Outputs[Index];
		CHECK(Output.OutputName == NAME_None);
		CHECK(Output.Mask == ColorMasks[Index][0]);
		CHECK(Output.MaskR == ColorMasks[Index][1]);
		CHECK(Output.MaskG == ColorMasks[Index][2]);
		CHECK(Output.MaskB == ColorMasks[Index][3]);
		CHECK(Output.MaskA == ColorMasks[Index][4]);
	}

	// Editing the channel names names the channel outputs and rebuilds the graph node; an empty name clears it.
	FRecordingHost Recording;
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };
	Color->ChannelNames.R = FText::FromString(TEXT("Wetness"));
	Color->ChannelNames.A = FText::FromString(TEXT("Moss"));
	FProperty* ChannelNamesProperty = FindFProperty<FProperty>(UMaterialExpressionVertexColor::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionVertexColor, ChannelNames));
	REQUIRE(ChannelNamesProperty != nullptr);
	FPropertyChangedEvent ChannelNamesChanged(ChannelNamesProperty);
	ChannelNamesChanged.SetActiveMemberProperty(ChannelNamesProperty);
	Color->PostEditChangeProperty(ChannelNamesChanged);
	CHECK(Recording.NumReconstructedNodes == 1);
	CHECK(Color->Outputs[0].OutputName == NAME_None);
	CHECK(Color->Outputs[1].OutputName == FName(TEXT("Wetness")));
	CHECK(Color->Outputs[2].OutputName == NAME_None);
	CHECK(Color->Outputs[3].OutputName == NAME_None);
	CHECK(Color->Outputs[4].OutputName == FName(TEXT("Moss")));
	Color->ChannelNames.R = FText::GetEmpty();
	Color->ApplyChannelNames();
	CHECK(Color->Outputs[1].OutputName == NAME_None);
	CHECK(Recording.NumReconstructedNodes == 1);

	CHECK(HFVCaption(AddExpression<UMaterialExpressionVertexNormalWS>(*Material)) == TEXT("VertexNormalWS"));
	CHECK(HFVCaption(AddExpression<UMaterialExpressionVertexTangentWS>(*Material)) == TEXT("VertexTangentWS"));
}

TEST_CASE("MaterialBuild::HairFontVertexExpressions::The vertex expressions translate", "[MaterialBuild][HairFontVertexExpressions]")
{
	const auto CountOf = [](const FString& Source, const TCHAR* Text)
	{
		int32 Count = 0;
		for (int32 Index = Source.Find(Text, ESearchCase::CaseSensitive); Index != INDEX_NONE; Index = Source.Find(Text, ESearchCase::CaseSensitive, ESearchDir::FromStart, Index + 1))
		{
			++Count;
		}
		return Count;
	};

	// The generated source reads some of these inputs on its own, so each expression is pinned by the reads it adds to a
	// material whose base color is a constant.
	FString BaselineSource;
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		const FTranslation Translation = HFVTranslateBaseColor(*Material, AddExpression<UMaterialExpressionConstant3Vector>(*Material));
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		BaselineSource = Translation.MaterialSource;
	}

	// Each reads its shader input.
	const auto CheckReads = [&](UMaterial& Material, UMaterialExpression* Expression, const TCHAR* Input)
	{
		const FTranslation Translation = HFVTranslateBaseColor(Material, Expression);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		INFO(Input);
		CHECK(CountOf(Translation.MaterialSource, Input) > CountOf(BaselineSource, Input));
	};
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		CheckReads(*Material, AddExpression<UMaterialExpressionVertexColor>(*Material), TEXT("Parameters.VertexColor"));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		CheckReads(*Material, AddExpression<UMaterialExpressionVertexNormalWS>(*Material), TEXT("Parameters.TangentToWorld[2]"));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		CheckReads(*Material, AddExpression<UMaterialExpressionVertexTangentWS>(*Material), TEXT("Parameters.TangentToWorld[0]"));
	}
}

TEST_CASE("MaterialBuild::HairFontVertexExpressions::The font expressions", "[MaterialBuild][HairFontVertexExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionFontSignedDistance* SignedDistance = AddExpression<UMaterialExpressionFontSignedDistance>(*Material);
	CHECK(HFVCaption(SignedDistance) == TEXT("Font Signed Distance"));
	REQUIRE(SignedDistance->Outputs.Num() == 4);
	CHECK(SignedDistance->Outputs[0].OutputName == FName(TEXT("Signed Distance")));
	CHECK(SignedDistance->Outputs[1].OutputName == FName(TEXT("Smooth Signed Distance")));
	CHECK(SignedDistance->Outputs[2].OutputName == FName(TEXT("Pixel Distance Factor")));
	CHECK(SignedDistance->Outputs[3].OutputName == FName(TEXT("Implicit Opacity")));
	CHECK(SignedDistance->bShowOutputNameOnPin);
	CHECK_FALSE(SignedDistance->bShowMaskColorsOnPin);

	UMaterialExpressionFontSample* Sample = AddExpression<UMaterialExpressionFontSample>(*Material);
	CHECK(HFVCaption(Sample) == TEXT("Font Sample"));
	CHECK(Sample->Outputs.Num() == 5);
	CHECK_FALSE(Sample->bCollapsed);
	CHECK(Sample->GetWidth() == ME_STD_THUMBNAIL_SZ + ME_STD_BORDER * 2);
	CHECK(Sample->CanReferenceTexture());
	CHECK(Sample->GetReferencedTexture() == nullptr);

	// The referenced texture is the texture of the font page; the search matches the font name.
	const TStrongObjectPtr<UTexture2D> Page(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<UFont> Font = HFVNewFont(Page.Get());
	Sample->Font = Font.Get();
	CHECK(Sample->GetReferencedTexture() == Page.Get());
	Sample->FontTexturePage = 1;
	CHECK(Sample->GetReferencedTexture() == nullptr);
	CHECK(Sample->MatchesSearchQuery(*Font->GetName()));

	UMaterialExpressionFontSampleParameter* Parameter = AddExpression<UMaterialExpressionFontSampleParameter>(*Material);
	CHECK(Parameter->bIsParameterExpression);
	CHECK(Parameter->SortPriority == 32);
	CHECK(Parameter->HasAParameterName());
	CHECK(Parameter->CanRenameNode());
	Parameter->SetEditableName(TEXT("Glyphs"));
	CHECK(Parameter->GetParameterName() == FName(TEXT("Glyphs")));
	CHECK(Parameter->GetEditableName() == TEXT("Glyphs"));
	CHECK(HFVCaption(Parameter) == TEXT("Font Param|'Glyphs'"));
	CHECK(Parameter->MatchesSearchQuery(TEXT("Glyph")));
	CHECK(&Parameter->GetParameterExpressionId() == &Parameter->ExpressionGUID);

	// Setting the value by name stores the font and page only for the name of the parameter.
	CHECK_FALSE(Parameter->SetParameterValue(TEXT("Other"), Font.Get(), 0));
	CHECK(Parameter->Font == nullptr);
	CHECK(Parameter->SetParameterValue(TEXT("Glyphs"), Font.Get(), 0));
	CHECK(Parameter->Font == Font.Get());
	CHECK(Parameter->FontTexturePage == 0);
	CHECK(Parameter->MatchesSearchQuery(*Font->GetName()));
	FMaterialParameterMetadata Metadata;
	CHECK(Parameter->GetParameterValue(Metadata));
	CHECK(Metadata.Value.Type == EMaterialParameterType::Font);
	CHECK(Metadata.Value.Font.Value == Font.Get());
	CHECK(Metadata.Value.Font.Page == 0);

	// With the flag, each changed property is sent as a property edit; without it, or with the same value again, none is.
	TArray<FName> EditedProperties;
	const FDelegateHandle EditHandle = FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([&EditedProperties, Parameter](UObject* Object, FPropertyChangedEvent& Event)
	{
		if (Object == Parameter)
		{
			EditedProperties.Add(Event.GetPropertyName());
		}
	});
	ON_SCOPE_EXIT { FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(EditHandle); };
	CHECK(Parameter->SetParameterValue(TEXT("Glyphs"), Font.Get(), 1));
	CHECK(Parameter->FontTexturePage == 1);
	CHECK(EditedProperties.IsEmpty());
	CHECK(Parameter->SetParameterValue(TEXT("Glyphs"), Font.Get(), 0, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty));
	CHECK(Parameter->FontTexturePage == 0);
	CHECK(EditedProperties == TArray<FName>{ GET_MEMBER_NAME_CHECKED(UMaterialExpressionFontSampleParameter, FontTexturePage) });
	EditedProperties.Reset();
	CHECK(Parameter->SetParameterValue(TEXT("Glyphs"), nullptr, 0, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty));
	CHECK(Parameter->Font == nullptr);
	CHECK(EditedProperties == TArray<FName>{ GET_MEMBER_NAME_CHECKED(UMaterialExpressionFontSampleParameter, Font) });
	EditedProperties.Reset();
	CHECK(Parameter->SetParameterValue(TEXT("Glyphs"), nullptr, 0, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty));
	CHECK(EditedProperties.IsEmpty());
}

TEST_CASE("MaterialBuild::HairFontVertexExpressions::The font expressions translate", "[MaterialBuild][HairFontVertexExpressions]")
{
	// Without a font, the sample and the parameter report it.
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		const FTranslation Translation = HFVTranslateBaseColor(*Material, AddExpression<UMaterialExpressionFontSample>(*Material));
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(TEXT("Missing input Font")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionFontSampleParameter* Parameter = AddExpression<UMaterialExpressionFontSampleParameter>(*Material);
		Parameter->ParameterName = TEXT("Glyphs");
		const FTranslation Translation = HFVTranslateBaseColor(*Material, Parameter);
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(TEXT("Missing input Font")));
	}

	// A page out of range is reported with the number of pages.
	const TStrongObjectPtr<UTexture2D> Page(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<UFont> Font = HFVNewFont(Page.Get());
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionFontSample* Sample = AddExpression<UMaterialExpressionFontSample>(*Material);
		Sample->Font = Font.Get();
		Sample->FontTexturePage = 3;
		const FTranslation Translation = HFVTranslateBaseColor(*Material, Sample);
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(TEXT("Invalid font page 3. Max allowed is 1")));
	}

	// A runtime cached font can't be sampled.
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionFontSample* Sample = AddExpression<UMaterialExpressionFontSample>(*Material);
		Font->FontCacheType = EFontCacheType::Runtime;
		Sample->Font = Font.Get();
		const FTranslation Translation = HFVTranslateBaseColor(*Material, Sample);
		Font->FontCacheType = EFontCacheType::Offline;
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(TEXT("only offline cached fonts can be sampled")));
	}

	// A valid page is sampled through a nameless texture uniform, so instances can't override it.
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionFontSample* Sample = AddExpression<UMaterialExpressionFontSample>(*Material);
		Sample->Font = Font.Get();
		const FTranslation Translation = HFVTranslateBaseColor(*Material, Sample);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(HFVAddsToSource(Translation, TEXT("Texture2DSample")));
		const auto& Entries = Translation.UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::Standard2D];
		REQUIRE(Entries.Num() == 1);
		CHECK(Entries[0].ParameterInfo.GetName().IsNone());
	}

	// A named font parameter with a valid page is sampled through a texture parameter of its name.
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionFontSampleParameter* Parameter = AddExpression<UMaterialExpressionFontSampleParameter>(*Material);
		Parameter->ParameterName = TEXT("Glyphs");
		Parameter->Font = Font.Get();
		const FTranslation Translation = HFVTranslateBaseColor(*Material, Parameter);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(HFVAddsToSource(Translation, TEXT("Texture2DSample")));
		const auto& Entries = Translation.UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::Standard2D];
		REQUIRE(Entries.Num() == 1);
		CHECK(Entries[0].ParameterInfo.GetName() == FName(TEXT("Glyphs")));
	}
}

TEST_CASE("MaterialBuild::HairFontVertexExpressions::The hair expressions", "[MaterialBuild][HairFontVertexExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	UMaterialExpressionHairAttributes* Attributes = AddExpression<UMaterialExpressionHairAttributes>(*Material);
	CHECK(HFVCaption(Attributes) == TEXT("Hair Attributes"));
	CHECK(Attributes->bUseTangentSpace);
	CHECK(Attributes->bShowOutputNameOnPin);
	REQUIRE(Attributes->Outputs.Num() == 16);
	CHECK(Attributes->Outputs[0].OutputName == FName(TEXT("U")));
	CHECK(Attributes->Outputs[5].OutputName == FName(TEXT("Tangent")));
	CHECK(Attributes->Outputs[15].OutputName == FName(TEXT("Clump ID")));
	// U and V, and Length and Radius, are the first and second components of one hair value.
	for (const int32 FirstIndex : { 0, 2 })
	{
		const FExpressionOutput& First = Attributes->Outputs[FirstIndex];
		const FExpressionOutput& Second = Attributes->Outputs[FirstIndex + 1];
		CHECK((First.Mask && First.MaskR && !First.MaskG && !First.MaskB && !First.MaskA));
		CHECK((Second.Mask && !Second.MaskR && Second.MaskG && !Second.MaskB && !Second.MaskA));
	}
	// Each output has its own tooltip; an index past them gives the tooltip of the base expression.
	TSet<FString> OutputToolTips;
	for (int32 Index = 0; Index < 16; ++Index)
	{
		TArray<FString> ToolTip;
		Attributes->GetConnectorToolTip(INDEX_NONE, Index, ToolTip);
		REQUIRE(ToolTip.Num() == 1);
		OutputToolTips.Add(ToolTip[0]);
	}
	CHECK(OutputToolTips.Num() == 16);
	TArray<FString> ToolTip;
	Attributes->GetConnectorToolTip(INDEX_NONE, 0, ToolTip);
	CHECK(ToolTip[0].StartsWith(TEXT("The U coordinates of hair.")));
	TArray<FString> TangentToolTip;
	Attributes->GetConnectorToolTip(INDEX_NONE, 5, TangentToolTip);
	CHECK(TangentToolTip[0] != ToolTip[0]);
	TArray<FString> PastToolTip;
	Attributes->GetConnectorToolTip(INDEX_NONE, 16, PastToolTip);
	TArray<FString> BaseToolTip;
	Attributes->UMaterialExpression::GetConnectorToolTip(INDEX_NONE, INDEX_NONE, BaseToolTip);
	CHECK(PastToolTip == BaseToolTip);

	UMaterialExpressionHairColor* Color = AddExpression<UMaterialExpressionHairColor>(*Material);
	CHECK(HFVCaption(Color) == TEXT("Hair Color"));
	REQUIRE(Color->Outputs.Num() == 1);
	CHECK(Color->Outputs[0].OutputName == FName(TEXT("Color")));
	CHECK(Color->bShowOutputNameOnPin);
}

TEST_CASE("MaterialBuild::HairFontVertexExpressions::The hair expressions translate", "[MaterialBuild][HairFontVertexExpressions]")
{
	// The hair color without inputs reads the default melanin, redness and dye color: it translates as with those inputs connected.
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		const FTranslation Translation = HFVTranslateBaseColor(*Material, AddExpression<UMaterialExpressionHairColor>(*Material));
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(HFVAddsToSource(Translation, TEXT("MaterialExpressionGetHairColorFromMelanin(")));

		const TStrongObjectPtr<UMaterial> Connected = NewMaterial();
		UMaterialExpressionHairColor* Color = AddExpression<UMaterialExpressionHairColor>(*Connected);
		UMaterialExpressionConstant* Melanin = AddExpression<UMaterialExpressionConstant>(*Connected);
		Melanin->R = 0.5f;
		Color->Melanin.Connect(0, Melanin);
		UMaterialExpressionConstant* Redness = AddExpression<UMaterialExpressionConstant>(*Connected);
		Redness->R = 0.0f;
		Color->Redness.Connect(0, Redness);
		UMaterialExpressionConstant3Vector* DyeColor = AddExpression<UMaterialExpressionConstant3Vector>(*Connected);
		DyeColor->Constant = FLinearColor(1.0f, 1.0f, 1.0f);
		Color->DyeColor.Connect(0, DyeColor);
		const FTranslation ConnectedTranslation = HFVTranslateBaseColor(*Connected, Color);
		INFO(ConnectedTranslation.AllErrors());
		REQUIRE(ConnectedTranslation.bSucceeded);
		CHECK(ConnectedTranslation.MaterialSource == Translation.MaterialSource);
	}

	// Every hair attribute output translates to its own read, in tangent and in world space; the tangent output depends on the space.
	FString TangentSource[2];
	for (const bool bUseTangentSpace : { true, false })
	{
		TSet<FString> OutputSources;
		for (int32 OutputIndex = 0; OutputIndex < 16; ++OutputIndex)
		{
			const TStrongObjectPtr<UMaterial> Material = NewMaterial();
			UMaterialExpressionHairAttributes* Attributes = AddExpression<UMaterialExpressionHairAttributes>(*Material);
			Attributes->bUseTangentSpace = bUseTangentSpace;
			const FTranslation Translation = HFVTranslateBaseColor(*Material, Attributes, OutputIndex);
			INFO(FString::Printf(TEXT("Output %d, tangent space %d: %s"), OutputIndex, bUseTangentSpace, *Translation.AllErrors()));
			CHECK(Translation.bSucceeded);
			OutputSources.Add(Translation.MaterialSource);
			if (OutputIndex == 5)
			{
				TangentSource[bUseTangentSpace ? 1 : 0] = Translation.MaterialSource;
			}
		}
		CHECK(OutputSources.Num() == 16);
	}
	CHECK(TangentSource[0] != TangentSource[1]);
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
