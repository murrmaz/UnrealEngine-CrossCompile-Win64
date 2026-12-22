// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "MaterialCachedData.h"
#include "MaterialShaderType.h"
#include "Materials/MaterialLayerPalette.h"
#include "Materials/MaterialLayerPaletteUtils.h"
#include "Materials/MaterialLayerSlotTable.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAggregate.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionDynamicLayers.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSpeedTree.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialFunctionMaterialLayer.h"
#include "Materials/MaterialFunctionMaterialLayerBlend.h"
#include "Materials/MaterialFunctionMaterialLayerBlendInstance.h"
#include "Materials/MaterialFunctionMaterialLayerInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "Materials/Translation/MaterialLayerTranslation.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "MIR/Tests/MIRTestUtils.h"
#include "Misc/App.h"
#include "RenderUtils.h"
#include "Shader.h"
#include "VertexFactory.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::MaterialLayerPaletteTranslationTests
{
	using namespace UE::MaterialTranslationTests;

	static constexpr EShaderPlatform TestShaderPlatform = SP_PCD3D_SM6;

	template <typename TObject>
	static TStrongObjectPtr<TObject> NewTransient(TCHAR const* InName)
	{
		return TStrongObjectPtr<TObject>(NewObject<TObject>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), TObject::StaticClass(), InName), RF_Transient));
	}

	static UMaterialExpressionFunctionInput* AddAttributesInput(UMaterialFunction& InOutFunction, FName InName, const EBlendInputRelevance InRelevance, const int32 InSortPriority)
	{
		UMaterialExpressionFunctionInput* const Input = AddExpression<UMaterialExpressionFunctionInput>(InOutFunction);
		Input->InputName = InName;
		Input->InputType = FunctionInput_MaterialAttributes;
		Input->BlendInputRelevance = InRelevance;
		Input->SortPriority = InSortPriority;
		Input->ConditionallyGenerateId(true);
		return Input;
	}

	static void AddAttributesOutput(UMaterialFunction& InOutFunction, UMaterialExpression* InResult)
	{
		UMaterialExpressionFunctionOutput* const Output = AddExpression<UMaterialExpressionFunctionOutput>(InOutFunction);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, InResult);
		Output->ConditionallyGenerateId(true);
	}

	// A layer multiplying the base colour of its payload by the vector parameter InTintName.
	static TStrongObjectPtr<UMaterialFunctionMaterialLayer> NewTintLayer(FName InTintName)
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = NewTransient<UMaterialFunctionMaterialLayer>(TEXT("ML_LayerPaletteTest"));
		Layer->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);

		UMaterialExpressionFunctionInput* const Payload = AddAttributesInput(*Layer, TEXT("Payload"), EBlendInputRelevance::General, 0);
		UMaterialExpressionBreakMaterialAttributes* const Break = AddExpression<UMaterialExpressionBreakMaterialAttributes>(*Layer);
		Break->MaterialAttributes.Connect(0, Payload);

		UMaterialExpressionVectorParameter* const Tint = AddExpression<UMaterialExpressionVectorParameter>(*Layer);
		Tint->ParameterName = InTintName;
		Tint->DefaultValue = FLinearColor(0.5f, 0.25f, 0.125f, 1.0f);

		// Output 0 of the break is the base colour.
		UMaterialExpressionMultiply* const Multiply = AddExpression<UMaterialExpressionMultiply>(*Layer);
		Multiply->A.Connect(0, Break);
		Multiply->B.Connect(0, Tint);

		UMaterialExpressionMakeMaterialAttributes* const Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Layer);
		Make->BaseColor.Connect(0, Multiply);
		AddAttributesOutput(*Layer, Make);
		return Layer;
	}

	// A blend mixing the base colours of its bottom and top payloads by the scalar parameter InWeightName.
	static TStrongObjectPtr<UMaterialFunctionMaterialLayerBlend> NewLerpBlend(FName InWeightName)
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayerBlend> Blend = NewTransient<UMaterialFunctionMaterialLayerBlend>(TEXT("MLB_LayerPaletteTest"));
		Blend->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);

		UMaterialExpressionFunctionInput* const Bottom = AddAttributesInput(*Blend, TEXT("Bottom"), EBlendInputRelevance::Bottom, 0);
		UMaterialExpressionFunctionInput* const Top = AddAttributesInput(*Blend, TEXT("Top"), EBlendInputRelevance::Top, 1);
		UMaterialExpressionBreakMaterialAttributes* const BreakBottom = AddExpression<UMaterialExpressionBreakMaterialAttributes>(*Blend);
		BreakBottom->MaterialAttributes.Connect(0, Bottom);
		UMaterialExpressionBreakMaterialAttributes* const BreakTop = AddExpression<UMaterialExpressionBreakMaterialAttributes>(*Blend);
		BreakTop->MaterialAttributes.Connect(0, Top);

		UMaterialExpressionScalarParameter* const Weight = AddExpression<UMaterialExpressionScalarParameter>(*Blend);
		Weight->ParameterName = InWeightName;
		Weight->DefaultValue = 0.5f;

		UMaterialExpressionLinearInterpolate* const Lerp = AddExpression<UMaterialExpressionLinearInterpolate>(*Blend);
		Lerp->A.Connect(0, BreakBottom);
		Lerp->B.Connect(0, BreakTop);
		Lerp->Alpha.Connect(0, Weight);

		UMaterialExpressionMakeMaterialAttributes* const Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Blend);
		Make->BaseColor.Connect(0, Lerp);
		AddAttributesOutput(*Blend, Make);
		return Blend;
	}

	template <typename TInstance>
	static TStrongObjectPtr<TInstance> NewFinalInstance(UMaterialFunctionInterface* InParent)
	{
		TStrongObjectPtr<TInstance> Instance = NewTransient<TInstance>(TEXT("MLI_LayerPaletteTest"));
		Instance->SetParent(InParent);
		Instance->bFinal = true;
		return Instance;
	}

	// The functions of a palette of two layers and one blend, and the palette.
	struct FTestPalette
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayer> LayerFunctions[2];
		TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Layers[2];
		TStrongObjectPtr<UMaterialFunctionMaterialLayerBlend> BlendFunction;
		TStrongObjectPtr<UMaterialFunctionMaterialLayerBlendInstance> Blend;
		FMaterialLayerPalette Palette;

		FTestPalette()
		{
			// The first layer reads a parameter the base material reads too.
			LayerFunctions[0] = NewTintLayer(TEXT("SharedTint"));
			LayerFunctions[1] = NewTintLayer(TEXT("LayerTint"));
			for (int32 LayerIndex = 0; LayerIndex < 2; ++LayerIndex)
			{
				Layers[LayerIndex] = NewFinalInstance<UMaterialFunctionMaterialLayerInstance>(LayerFunctions[LayerIndex].Get());
				Palette.Layers.Add(Layers[LayerIndex].Get());
			}
			BlendFunction = NewLerpBlend(TEXT("BlendWeight"));
			Blend = NewFinalInstance<UMaterialFunctionMaterialLayerBlendInstance>(BlendFunction.Get());
			Palette.Blends.Add(Blend.Get());
		}
	};

	// A material whose attributes are a base colour, the vector parameter SharedTint, run through a Dynamic Layers
	// expression when bInWithExpression is set, translated with InProfile. OutMake, when set, receives the expression that
	// makes the attributes.
	static TStrongObjectPtr<UMaterial> NewBaseMaterial(const bool bInWithExpression = true, const EMaterialTranslatorProfile InProfile = EMaterialTranslatorProfile::Standard, UMaterialExpressionMakeMaterialAttributes** OutMake = nullptr)
	{
		TStrongObjectPtr<UMaterial> Material = NewTestMaterial(InProfile);
		Material->bUseMaterialAttributes = true;

		UMaterialExpressionVectorParameter* const Tint = AddExpression<UMaterialExpressionVectorParameter>(*Material);
		Tint->ParameterName = TEXT("SharedTint");
		Tint->DefaultValue = FLinearColor(1.0f, 0.5f, 0.25f, 1.0f);
		UMaterialExpressionMakeMaterialAttributes* const Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Material);
		Make->BaseColor.Connect(0, Tint);
		if (OutMake)
		{
			*OutMake = Make;
		}

		UMaterialExpression* Result = Make;
		if (bInWithExpression)
		{
			UMaterialExpressionDynamicLayers* const Layers = AddExpression<UMaterialExpressionDynamicLayers>(*Material);
			Layers->Input.Connect(0, Make);
			Result = Layers;
		}
		Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, Result);
		return Material;
	}

	// Translates InMaterial with InPalette as its material layer palette.
	static bool TranslateWithPalette(FTranslation& InOutTranslation, UMaterial& InMaterial, FMaterialLayerPalette const& InPalette, const bool bInForceDispatch)
	{
		InOutTranslation.bForceMaterialLayerDispatch = bInForceDispatch;
		InOutTranslation.ModifyStaticParameters = [&InPalette](FStaticParameterSet& InOutStaticParameters)
		{
			InOutStaticParameters.MaterialLayerPalette = InPalette;
		};
		return InOutTranslation.Translate(InMaterial);
	}

	static int32 CountUniformValues(FMaterialUniformTable const& InTable, const EMaterialUniformValue InValue)
	{
		int32 Count = 0;
		for (FMaterialUniformValueInfo const& UniformValue : InTable.UniformValues)
		{
			Count += UniformValue.Value == InValue ? 1 : 0;
		}
		return Count;
	}

	// An aggregate of one scalar attribute, Wetness.
	static TStrongObjectPtr<UMaterialAggregate> NewWetnessAggregate()
	{
		TStrongObjectPtr<UMaterialAggregate> Aggregate = NewTransient<UMaterialAggregate>(TEXT("MA_LayerPaletteTest"));
		FMaterialAggregateAttribute& Attribute = Aggregate->Attributes.AddDefaulted_GetRef();
		Attribute.Name = TEXT("Wetness");
		Attribute.Type = EMaterialAggregateAttributeType::Float1;
		Attribute.DefaultValue = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
		return Aggregate;
	}

	// An expression making a value of InAggregate whose first attribute is InValue. Output 0 is the aggregate.
	template <typename TOwner>
	static UMaterialExpressionAggregate* AddMakeFirstAttribute(TOwner& InOutOwner, UMaterialAggregate* InAggregate, UMaterialExpression* InValue, const int32 InValueOutputIndex)
	{
		UMaterialExpressionAggregate* const Make = AddExpression<UMaterialExpressionAggregate>(InOutOwner);
		Make->Kind = EMaterialExpressionMakeAggregateKind::UserDefined;
		Make->UserAggregate = InAggregate;
		Make->AttributeNames.Add(InAggregate->Attributes[0].Name);
		FMaterialExpressionAggregateEntry& Entry = Make->Entries.AddDefaulted_GetRef();
		Entry.AttributeIndex = 0;
		Entry.Input.Connect(InValueOutputIndex, InValue);
		Make->Outputs.SetNum(2);
		return Make;
	}

	// An expression reading the first attribute of InAggregate out of InSource. Output 1 is the attribute.
	template <typename TOwner>
	static UMaterialExpressionAggregate* AddBreakFirstAttribute(TOwner& InOutOwner, UMaterialAggregate* InAggregate, UMaterialExpression* InSource)
	{
		UMaterialExpressionAggregate* const Break = AddExpression<UMaterialExpressionAggregate>(InOutOwner);
		Break->Kind = EMaterialExpressionMakeAggregateKind::UserDefined;
		Break->UserAggregate = InAggregate;
		Break->PrototypeInput.Connect(0, InSource);
		Break->AttributeNames.Add(InAggregate->Attributes[0].Name);
		Break->Entries.AddDefaulted_GetRef().AttributeIndex = 0;
		Break->Outputs.SetNum(2);
		return Break;
	}

	static UMaterialExpressionFunctionInput* AddAggregateInput(UMaterialFunction& InOutFunction, FName InName, UMaterialAggregate* InAggregate, const EBlendInputRelevance InRelevance, const int32 InSortPriority)
	{
		UMaterialExpressionFunctionInput* const Input = AddAttributesInput(InOutFunction, InName, InRelevance, InSortPriority);
		Input->InputType = FunctionInput_Aggregate;
		Input->InputAggregate = InAggregate;
		return Input;
	}

	static void AddAggregateOutput(UMaterialFunction& InOutFunction, UMaterialAggregate* InAggregate, UMaterialExpression* InResult)
	{
		UMaterialExpressionFunctionOutput* const Output = AddExpression<UMaterialExpressionFunctionOutput>(InOutFunction);
		Output->OutputName = TEXT("Result");
		Output->OutputAggregate = InAggregate;
		Output->A.Connect(0, InResult);
		Output->ConditionallyGenerateId(true);
	}

	// A layer over InAggregate adding the scalar parameter InAmountName to the first attribute of its payload.
	static TStrongObjectPtr<UMaterialFunctionMaterialLayer> NewAggregateLayer(UMaterialAggregate* InAggregate, FName InAmountName)
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = NewTransient<UMaterialFunctionMaterialLayer>(TEXT("ML_LayerPaletteAggregateTest"));
		Layer->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);

		UMaterialExpressionFunctionInput* const Payload = AddAggregateInput(*Layer, TEXT("Payload"), InAggregate, EBlendInputRelevance::General, 0);
		UMaterialExpressionAggregate* const Break = AddBreakFirstAttribute(*Layer, InAggregate, Payload);

		UMaterialExpressionScalarParameter* const Amount = AddExpression<UMaterialExpressionScalarParameter>(*Layer);
		Amount->ParameterName = InAmountName;
		Amount->DefaultValue = 0.25f;

		UMaterialExpressionAdd* const Add = AddExpression<UMaterialExpressionAdd>(*Layer);
		Add->A.Connect(1, Break);
		Add->B.Connect(0, Amount);

		AddAggregateOutput(*Layer, InAggregate, AddMakeFirstAttribute(*Layer, InAggregate, Add, 0));
		return Layer;
	}

	// A blend over InAggregate mixing the first attribute of its bottom and top payloads by the scalar parameter
	// InWeightName.
	static TStrongObjectPtr<UMaterialFunctionMaterialLayerBlend> NewAggregateBlend(UMaterialAggregate* InAggregate, FName InWeightName)
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayerBlend> Blend = NewTransient<UMaterialFunctionMaterialLayerBlend>(TEXT("MLB_LayerPaletteAggregateTest"));
		Blend->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);

		UMaterialExpressionFunctionInput* const Bottom = AddAggregateInput(*Blend, TEXT("Bottom"), InAggregate, EBlendInputRelevance::Bottom, 0);
		UMaterialExpressionFunctionInput* const Top = AddAggregateInput(*Blend, TEXT("Top"), InAggregate, EBlendInputRelevance::Top, 1);
		UMaterialExpressionAggregate* const BreakBottom = AddBreakFirstAttribute(*Blend, InAggregate, Bottom);
		UMaterialExpressionAggregate* const BreakTop = AddBreakFirstAttribute(*Blend, InAggregate, Top);

		UMaterialExpressionScalarParameter* const Weight = AddExpression<UMaterialExpressionScalarParameter>(*Blend);
		Weight->ParameterName = InWeightName;
		Weight->DefaultValue = 0.5f;

		UMaterialExpressionLinearInterpolate* const Lerp = AddExpression<UMaterialExpressionLinearInterpolate>(*Blend);
		Lerp->A.Connect(1, BreakBottom);
		Lerp->B.Connect(1, BreakTop);
		Lerp->Alpha.Connect(0, Weight);

		AddAggregateOutput(*Blend, InAggregate, AddMakeFirstAttribute(*Blend, InAggregate, Lerp, 0));
		return Blend;
	}

	// A material whose roughness is the first attribute of a value of InAggregate run through a Dynamic Layers
	// expression over that aggregate.
	static TStrongObjectPtr<UMaterial> NewAggregateBaseMaterial(UMaterialAggregate* InAggregate)
	{
		TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);

		UMaterialExpressionConstant* const Value = AddExpression<UMaterialExpressionConstant>(*Material);
		Value->R = 0.125f;
		UMaterialExpressionDynamicLayers* const Layers = AddExpression<UMaterialExpressionDynamicLayers>(*Material);
		Layers->PayloadAggregate = InAggregate;
		Layers->Input.Connect(0, AddMakeFirstAttribute(*Material, InAggregate, Value, 0));

		Material->GetEditorOnlyData()->Roughness.Connect(1, AddBreakFirstAttribute(*Material, InAggregate, Layers));
		return Material;
	}

	// A switch linked in an entry point of a module.
	struct FSwitchSite
	{
		MIR::FSwitch const* Switch = nullptr;
		int32 EntryPointIndex = INDEX_NONE;
		bool bInLoopBody = false;
	};

	// Collects the switches linked in InBlock and in every block nested in it, and the branches over an aggregate linked in
	// the body of a loop.
	static void CollectSwitchSites(MIR::FBlock const& InBlock, const int32 InEntryPointIndex, const bool bInLoopBody, TArray<FSwitchSite>& OutSites, TArray<MIR::FBranch const*>& OutAggregateBranchesInLoops)
	{
		for (MIR::FInstruction const* Instr = InBlock.Instructions; Instr; Instr = Instr->GetNext(InEntryPointIndex))
		{
			if (MIR::FLoop const* Loop = Instr->As<MIR::FLoop>())
			{
				CollectSwitchSites(Loop->BodyBlock[InEntryPointIndex], InEntryPointIndex, true, OutSites, OutAggregateBranchesInLoops);
			}
			else if (MIR::FBranch const* Branch = Instr->As<MIR::FBranch>())
			{
				if (bInLoopBody && Branch->Type.AsAggregate())
				{
					OutAggregateBranchesInLoops.Add(Branch);
				}
				CollectSwitchSites(Branch->TrueBlock[InEntryPointIndex], InEntryPointIndex, bInLoopBody, OutSites, OutAggregateBranchesInLoops);
				CollectSwitchSites(Branch->FalseBlock[InEntryPointIndex], InEntryPointIndex, bInLoopBody, OutSites, OutAggregateBranchesInLoops);
			}
			else if (MIR::FSwitch const* Switch = Instr->As<MIR::FSwitch>())
			{
				OutSites.Add({ .Switch = Switch, .EntryPointIndex = InEntryPointIndex, .bInLoopBody = bInLoopBody });
				for (int32 UseIndex = MIR::FSwitch::DefaultUseIndex; UseIndex < Switch->GetUses().Num(); ++UseIndex)
				{
					CollectSwitchSites(Switch->GetArmBlock(InEntryPointIndex, UseIndex), InEntryPointIndex, bInLoopBody, OutSites, OutAggregateBranchesInLoops);
				}
			}
		}
	}

	static void CollectSwitchSites(MIR::FModule const& InModule, TArray<FSwitchSite>& OutSites, TArray<MIR::FBranch const*>& OutAggregateBranchesInLoops)
	{
		for (int32 EntryPointIndex = 0; EntryPointIndex < InModule.GetNumEntryPoints(); ++EntryPointIndex)
		{
			CollectSwitchSites(InModule.GetEntryPoint(EntryPointIndex).RootBlock, EntryPointIndex, false, OutSites, OutAggregateBranchesInLoops);
		}
	}

	// Returns whether every switch of InModule is in the body of a loop and each of its cases is a call linked in the block
	// of that case, so that a layer or blend only runs when its slot selects it. A branch over an aggregate in a loop body
	// fails too: it splits per attribute and would place the calls of its arms in the loop body. OutNumSwitches is the
	// number of distinct switches, whatever the number of entry points each is linked in.
	static bool AreDispatchCallsInTheirCases(FAutomationTestBase& InOutTest, MIR::FModule const& InModule, int32& OutNumSwitches)
	{
		TArray<FSwitchSite> Sites;
		TArray<MIR::FBranch const*> AggregateBranchesInLoops;
		CollectSwitchSites(InModule, Sites, AggregateBranchesInLoops);

		bool bInTheirCases = true;
		TSet<MIR::FSwitch const*> Switches;
		for (FSwitchSite const& Site : Sites)
		{
			Switches.Add(Site.Switch);
			if (!Site.bInLoopBody)
			{
				InOutTest.AddError(FString::Printf(TEXT("A switch of entry point %d is not in the body of a loop."), Site.EntryPointIndex));
				bInTheirCases = false;
			}
			for (int32 CaseIndex = 0; CaseIndex < Site.Switch->NumCases; ++CaseIndex)
			{
				MIR::FCall const* const Call = Site.Switch->GetCase(CaseIndex)->As<MIR::FCall>();
				if (!Call)
				{
					InOutTest.AddError(FString::Printf(TEXT("Case %d of a switch of entry point %d is not a call."), CaseIndex, Site.EntryPointIndex));
					bInTheirCases = false;
					continue;
				}
				if (Call->Linkage[Site.EntryPointIndex].Block != &Site.Switch->GetArmBlock(Site.EntryPointIndex, Site.Switch->GetCaseUseIndex(CaseIndex)))
				{
					InOutTest.AddError(FString::Printf(TEXT("The call of case %d of a switch of entry point %d is not linked in the block of its case."), CaseIndex, Site.EntryPointIndex));
					bInTheirCases = false;
				}
			}
		}
		if (!AggregateBranchesInLoops.IsEmpty())
		{
			InOutTest.AddError(FString::Printf(TEXT("%d branches over an aggregate are in the body of a loop."), AggregateBranchesInLoops.Num()));
			bInTheirCases = false;
		}
		OutNumSwitches = Switches.Num();
		return bInTheirCases;
	}

}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerPaletteTranslationDispatchTest, "System.Engine.Materials.MaterialLayers.Translation.Dispatch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerPaletteTranslationDispatchTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerPaletteTranslationTests;
	using UE::MIRTests::CountOccurrences;

	const FTestPalette Palette;
	const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();

	FTranslation Translation{ TestShaderPlatform };
	const bool bTranslated = TranslateWithPalette(Translation, *Material, Palette.Palette, /*bInForceDispatch*/ true);
	UTEST_TRUE(*FString::Printf(TEXT("the palette material translates: %s"), *FString::Join(Translation.Errors, TEXT(" | "))), bTranslated);

	const FString All = Translation.TranslateToHLSL();
	FString const* const Functions = Translation.ShaderParameters.Find(TEXT("custom_functions"));
	UTEST_NOT_NULL("custom_functions is generated", Functions);

	UTEST_TRUE("the accessors are included", Functions->Contains(TEXT("#include \"/Engine/Private/MaterialLayer.ush\"")));

	// Every layer and blend of the palette is one function, called once from the slot loop.
	const int32 DispatchLoop = All.Find(TEXT("LOOP for (int _i"), ESearchCase::CaseSensitive);
	UTEST_TRUE("the slot loop is printed with LOOP", DispatchLoop != INDEX_NONE);
	TCHAR const* const BodyNames[] = { TEXT("_Layer0("), TEXT("_Layer1("), TEXT("_Blend0(") };
	for (TCHAR const* const BodyName : BodyNames)
	{
		const FString CallSite = FString(BodyName) + TEXT("Parameters, ");
		UTEST_EQUAL(*FString::Printf(TEXT("%s is called once"), BodyName), CountOccurrences(All, *CallSite), 1);
		UTEST_TRUE(*FString::Printf(TEXT("%s is called inside the slot loop"), BodyName), All.Find(CallSite, ESearchCase::CaseSensitive) > DispatchLoop);
	}

	// Each layer and blend runs only in its own case, a MaterialAttributes payload being selected whole.
	int32 NumSwitches = 0;
	UTEST_TRUE("every layer and blend call is linked in the block of its case", AreDispatchCallsInTheirCases(*this, Translation.Module, NumSwitches));
	UTEST_TRUE("the layers and the blends are selected by switches", NumSwitches >= 2);
	const bool bSwitchesInOrder = UE::MIRTests::ContainsInOrder(All, {
		TEXT("LOOP for (int _i"),
		TEXT("BRANCH switch ("), TEXT("case 0:"), TEXT("_Layer0(Parameters, "), TEXT("break;"), TEXT("case 1:"), TEXT("_Layer1(Parameters, "), TEXT("break;"), TEXT("default:"),
		TEXT("BRANCH switch ("), TEXT("case 0:"), TEXT("_Blend0(Parameters, "), TEXT("break;"), TEXT("default:") });
	UTEST_TRUE("the switches are printed in the slot loop, each call in its case", bSwitchesInOrder);

	// The switches have one case per layer and per blend, so an empty slot (InvalidCase) and a case equal to the palette
	// count take the default arm: the running value for the layer, the result of the layer for the blend.
	{
		TArray<FSwitchSite> Sites;
		TArray<MIR::FBranch const*> AggregateBranchesInLoops;
		CollectSwitchSites(Translation.Module, Sites, AggregateBranchesInLoops);
		MIR::FSwitch const* LayerSwitch = nullptr;
		for (FSwitchSite const& Site : Sites)
		{
			if (Site.Switch->GetDefault()->As<MIR::FLoopIterationValue>())
			{
				LayerSwitch = Site.Switch;
			}
		}
		UTEST_NOT_NULL("the layer switch defaults to the running value", LayerSwitch);
		UTEST_EQUAL("the layer switch has one case per layer", LayerSwitch->NumCases, Palette.Palette.Layers.Num());
		MIR::FSwitch const* BlendSwitch = nullptr;
		for (FSwitchSite const& Site : Sites)
		{
			if (Site.Switch->GetDefault() == LayerSwitch)
			{
				BlendSwitch = Site.Switch;
			}
		}
		UTEST_NOT_NULL("the blend switch defaults to the result of the layer", BlendSwitch);
		UTEST_EQUAL("the blend switch has one case per blend", BlendSwitch->NumCases, Palette.Palette.Blends.Num());
		UTEST_TRUE("the empty slot case is not a case of the palette", static_cast<int32>(UE::MaterialLayers::InvalidCase) >= LayerSwitch->NumCases && static_cast<int32>(UE::MaterialLayers::InvalidCase) >= BlendSwitch->NumCases);
	}
	UTEST_TRUE("the slot is selected", All.Contains(TEXT("DL_SelectSlot(")));
	UTEST_TRUE("the layers read their buffer", Functions->Contains(TEXT("DL_Load(Buffer, ")));

	// Each one has a uniform table of its own, the root keeps its parameters and gets the slot table.
	FMaterialModuleData const& Data = FMaterialModuleData::Get(Translation.Module);
	UTEST_EQUAL("one table per layer and blend, and the root", Data.GetAllUniformTableData().Num(), 4);
	FMaterialUniformTable const& RootTable = Data.GetAllUniformTableData()[0].GetUniformTable();
	UTEST_TRUE("the root reads its own tint", FTranslationTestHarness::HasNumericParameter(RootTable, EMaterialParameterType::Vector, TEXT("SharedTint")));
	UTEST_FALSE("the root reads no layer parameter", FTranslationTestHarness::HasNumericParameter(RootTable, EMaterialParameterType::Vector, TEXT("LayerTint")) || FTranslationTestHarness::HasNumericParameter(RootTable, EMaterialParameterType::Scalar, TEXT("BlendWeight")));
	UTEST_EQUAL("the root holds the slot table", CountUniformValues(RootTable, EMaterialUniformValue::MaterialLayerSlotTable), UE::MaterialLayers::SlotTableNumVectors);
	UTEST_TRUE("layer 0 reads the tint of the same name from its own table", FTranslationTestHarness::HasNumericParameter(Data.GetAllUniformTableData()[1].GetUniformTable(), EMaterialParameterType::Vector, TEXT("SharedTint")));
	UTEST_TRUE("layer 1 reads its tint", FTranslationTestHarness::HasNumericParameter(Data.GetAllUniformTableData()[2].GetUniformTable(), EMaterialParameterType::Vector, TEXT("LayerTint")));
	UTEST_TRUE("the blend reads its weight", FTranslationTestHarness::HasNumericParameter(Data.GetAllUniformTableData()[3].GetUniformTable(), EMaterialParameterType::Scalar, TEXT("BlendWeight")));
	UTEST_EQUAL("a layer holds no slot table", CountUniformValues(Data.GetAllUniformTableData()[1].GetUniformTable(), EMaterialUniformValue::MaterialLayerSlotTable), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerPaletteTranslationAggregatePayloadTest, "System.Engine.Materials.MaterialLayers.Translation.AggregatePayload", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerPaletteTranslationAggregatePayloadTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerPaletteTranslationTests;
	using UE::MIRTests::CountOccurrences;

	const TStrongObjectPtr<UMaterialAggregate> Aggregate = NewWetnessAggregate();
	const TStrongObjectPtr<UMaterialFunctionMaterialLayer> LayerFunction = NewAggregateLayer(Aggregate.Get(), TEXT("LayerWetness"));
	const TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Layer = NewFinalInstance<UMaterialFunctionMaterialLayerInstance>(LayerFunction.Get());
	const TStrongObjectPtr<UMaterialFunctionMaterialLayerBlend> BlendFunction = NewAggregateBlend(Aggregate.Get(), TEXT("BlendWeight"));
	const TStrongObjectPtr<UMaterialFunctionMaterialLayerBlendInstance> Blend = NewFinalInstance<UMaterialFunctionMaterialLayerBlendInstance>(BlendFunction.Get());

	// The palette of a material whose Dynamic Layers expression is over the aggregate.
	FMaterialLayerPalette Palette;
	Palette.Layers.Add(Layer.Get());
	Palette.Blends.Add(Blend.Get());
	const TStrongObjectPtr<UMaterial> Material = NewAggregateBaseMaterial(Aggregate.Get());
	{
		FTranslation Translation{ TestShaderPlatform };
		const bool bTranslated = TranslateWithPalette(Translation, *Material, Palette, /*bInForceDispatch*/ true);
		UTEST_TRUE(*FString::Printf(TEXT("the palette material translates: %s"), *FString::Join(Translation.Errors, TEXT(" | "))), bTranslated);

		const FString All = Translation.TranslateToHLSL();
		for (TCHAR const* const BodyName : { TEXT("_Layer0("), TEXT("_Blend0(") })
		{
			UTEST_EQUAL(*FString::Printf(TEXT("%s is called once"), BodyName), CountOccurrences(All, *(FString(BodyName) + TEXT("Parameters, "))), 1);
		}

		// A custom aggregate payload is selected whole as MaterialAttributes is, each call in its case.
		int32 NumSwitches = 0;
		UTEST_TRUE("every layer and blend call is linked in the block of its case", AreDispatchCallsInTheirCases(*this, Translation.Module, NumSwitches));
		UTEST_TRUE("the layer and the blend are selected by switches", NumSwitches >= 2);

		FMaterialModuleData const& Data = FMaterialModuleData::Get(Translation.Module);
		UTEST_EQUAL("one table for the layer, one for the blend, and the root", Data.GetAllUniformTableData().Num(), 3);
		UTEST_TRUE("the layer reads its amount from its own table", FTranslationTestHarness::HasNumericParameter(Data.GetAllUniformTableData()[1].GetUniformTable(), EMaterialParameterType::Scalar, TEXT("LayerWetness")));
	}

	// A MaterialAttributes layer cannot be stacked over the aggregate, nor a layer over the aggregate over
	// MaterialAttributes.
	{
		const FTestPalette AttributesPalette;
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a MaterialAttributes palette fails under an expression over an aggregate", TranslateWithPalette(Translation, *Material, AttributesPalette.Palette, true));
		UTEST_TRUE("the error names the expression", Translation.HasError(TEXT("cannot be used by the Dynamic Layers expression")));
	}
	{
		const TStrongObjectPtr<UMaterial> AttributesMaterial = NewBaseMaterial();
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette over an aggregate fails under a MaterialAttributes expression", TranslateWithPalette(Translation, *AttributesMaterial, Palette, true));
		UTEST_TRUE("the error names the expression", Translation.HasError(TEXT("cannot be used by the Dynamic Layers expression")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerPaletteTranslationPassThroughTest, "System.Engine.Materials.MaterialLayers.Translation.PassThrough", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerPaletteTranslationPassThroughTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerPaletteTranslationTests;

	const FTestPalette Palette;
	const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();

	// Without a palette the expression outputs its input.
	{
		FTranslation Translation{ TestShaderPlatform };
		UTEST_TRUE("the material translates with no palette", Translation.TranslateOrError(*this, *Material));
		const FString All = Translation.TranslateToHLSL();
		UTEST_FALSE("no layer code with no palette", All.Contains(TEXT("DL_")) || All.Contains(TEXT("MaterialLayer.ush")));
	}

	// A shader platform that cannot run a palette translates the same way, palette or not.
	const EShaderPlatform Platforms[] = { SP_PCD3D_SM5, TestShaderPlatform };
	int32 NumPlatformsTested = 0;
	for (const EShaderPlatform Platform : Platforms)
	{
		if (!FDataDrivenShaderPlatformInfo::IsValid(Platform) || MaterialTranslation::SupportsMaterialLayerDispatch(Platform))
		{
			AddInfo(FString::Printf(TEXT("%s skipped: it is not available, or it can run a palette."), *LexToString(Platform)));
			continue;
		}

		FTranslation Translation{ Platform };
		const bool bTranslated = TranslateWithPalette(Translation, *Material, Palette.Palette, /*bInForceDispatch*/ false);
		UTEST_TRUE(*FString::Printf(TEXT("the palette material translates: %s"), *FString::Join(Translation.Errors, TEXT(" | "))), bTranslated);
		++NumPlatformsTested;
		const FString All = Translation.TranslateToHLSL();
		UTEST_FALSE("no layer code where the platform cannot run it", All.Contains(TEXT("DL_")) || All.Contains(TEXT("MaterialLayer.ush")));
		UTEST_EQUAL("only the root table", FMaterialModuleData::Get(Translation.Module).GetAllUniformTableData().Num(), 1);
	}
	if (NumPlatformsTested == 0)
	{
		AddWarning(TEXT("No shader platform that cannot run a palette was available, the pass-through of the palette was not tested."));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerPaletteTranslationVertexAttributesTest, "System.Engine.Materials.MaterialLayers.Translation.VertexAttributes", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerPaletteTranslationVertexAttributesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerPaletteTranslationTests;

	// The world position offset of the base material comes from an expression only the vertex stage can run. The layers
	// run in the compute stage and set none of the vertex attributes, so the palette must not bring that expression there.
	const FTestPalette Palette;
	UMaterialExpressionMakeMaterialAttributes* Make = nullptr;
	const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial(/*bInWithExpression*/ true, EMaterialTranslatorProfile::Standard, &Make);
	UTEST_NOT_NULL("the base material makes its attributes", Make);
	UMaterialExpressionSpeedTree* const VertexOnly = AddExpression<UMaterialExpressionSpeedTree>(*Material);
	Make->WorldPositionOffset.Connect(0, VertexOnly);

	{
		FTranslation Translation{ TestShaderPlatform };
		UTEST_TRUE("the material translates with no palette", Translation.TranslateOrError(*this, *Material));
	}
	{
		FTranslation Translation{ TestShaderPlatform };
		const bool bTranslated = TranslateWithPalette(Translation, *Material, Palette.Palette, /*bInForceDispatch*/ true);
		UTEST_TRUE(*FString::Printf(TEXT("the palette material translates: %s"), *FString::Join(Translation.Errors, TEXT(" | "))), bTranslated);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerPaletteTranslationErrorsTest, "System.Engine.Materials.MaterialLayers.Translation.Errors", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerPaletteTranslationErrorsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerPaletteTranslationTests;

	const FTestPalette Palette;

	// A palette needs the expression that runs it.
	{
		const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial(/*bInWithExpression*/ false);
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette with no Dynamic Layers expression fails", TranslateWithPalette(Translation, *Material, Palette.Palette, true));
		UTEST_TRUE("the error asks for exactly one expression", Translation.HasError(TEXT("it must have exactly one")));
	}

	// An entry with no function.
	{
		const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();
		FMaterialLayerPalette BadPalette = Palette.Palette;
		BadPalette.Layers.Add(nullptr);
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette with a null layer fails", TranslateWithPalette(Translation, *Material, BadPalette, true));
		UTEST_TRUE("the error names the entry", Translation.HasError(TEXT("has no function for layer 2")));
	}

	// A blend among the layers.
	{
		const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();
		FMaterialLayerPalette BadPalette = Palette.Palette;
		BadPalette.Layers.Add(Palette.Blend.Get());
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette with a blend among its layers fails", TranslateWithPalette(Translation, *Material, BadPalette, true));
		UTEST_TRUE("the error names the entry", Translation.HasError(TEXT("layer 2")));
	}

	// An entry that is not final, which a palette set without validation can hold.
	{
		const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();
		const TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> NonFinalLayer = NewFinalInstance<UMaterialFunctionMaterialLayerInstance>(Palette.LayerFunctions[0].Get());
		NonFinalLayer->bFinal = false;
		FMaterialLayerPalette BadPalette = Palette.Palette;
		BadPalette.Layers.Add(NonFinalLayer.Get());
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette with a layer that is not final fails", TranslateWithPalette(Translation, *Material, BadPalette, true));
		UTEST_TRUE("the error names the entry", Translation.HasError(TEXT("layer 2")));
		UTEST_TRUE("the error says the entry is not final", Translation.HasError(TEXT("is not a final material function instance")));
	}

	// More layers than a word of the slot table has cases for.
	{
		const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();
		FMaterialLayerPalette BadPalette = Palette.Palette;
		while (BadPalette.Layers.Num() <= UE::MaterialLayers::MaxPaletteCases)
		{
			BadPalette.Layers.Add(Palette.Layers[0].Get());
		}
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette with more layers than the slot table has cases for fails", TranslateWithPalette(Translation, *Material, BadPalette, true));
		UTEST_TRUE("the error gives the case limit", Translation.HasError(*FString::Printf(TEXT("it can hold at most %d of each"), UE::MaterialLayers::MaxPaletteCases)));
	}

	// More layers and blends than the module has free entry points for, each taking one, within the case limit.
	{
		const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();
		FMaterialLayerPalette BadPalette = Palette.Palette;
		while (BadPalette.Layers.Num() + BadPalette.Blends.Num() <= MIR::MaxEntryPoints)
		{
			BadPalette.Layers.Add(Palette.Layers[0].Get());
		}
		UTEST_TRUE("the palette stays within the case limit", BadPalette.Layers.Num() <= UE::MaterialLayers::MaxPaletteCases);
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette with more entries than free entry points fails", TranslateWithPalette(Translation, *Material, BadPalette, true));
		UTEST_TRUE("the error gives the entry point budget", Translation.HasError(TEXT("the material has room for at most")));
	}

	// An error raised by an expression of a layer traces back to the layer.
	{
		const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();
		const TStrongObjectPtr<UMaterialFunctionMaterialLayer> BrokenFunction = NewTransient<UMaterialFunctionMaterialLayer>(TEXT("ML_LayerPaletteBroken"));
		BrokenFunction->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);
		AddAttributesInput(*BrokenFunction, TEXT("Payload"), EBlendInputRelevance::General, 0);
		UMaterialExpressionTextureSample* const Sample = AddExpression<UMaterialExpressionTextureSample>(*BrokenFunction);
		Sample->Texture = nullptr;
		UMaterialExpressionMakeMaterialAttributes* const Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*BrokenFunction);
		Make->BaseColor.Connect(0, Sample);
		AddAttributesOutput(*BrokenFunction, Make);
		const TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> BrokenLayer = NewFinalInstance<UMaterialFunctionMaterialLayerInstance>(BrokenFunction.Get());

		FMaterialLayerPalette BadPalette = Palette.Palette;
		BadPalette.Layers.Add(BrokenLayer.Get());
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette with a layer whose expression fails fails", TranslateWithPalette(Translation, *Material, BadPalette, true));
		const FString CalledFrom = FString::Printf(TEXT("Called from: %s"), *BrokenLayer->GetName());
		UTEST_TRUE("the error of the expression names the layer it is called from", Translation.HasError(*CalledFrom));
	}

	// A material translated with the compatibility profile.
	{
		const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial(/*bInWithExpression*/ true, EMaterialTranslatorProfile::Compatibility);
		FTranslation Translation{ TestShaderPlatform };
		UTEST_FALSE("a palette material translated with the compatibility profile fails", TranslateWithPalette(Translation, *Material, Palette.Palette, true));
		UTEST_TRUE("the error names the profile", Translation.HasError(TEXT("require the Standard translator profile")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialLayerPaletteTranslationCompileTest, "System.Engine.Materials.MaterialLayers.Translation.Compile", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialLayerPaletteTranslationCompileTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialLayerPaletteTranslationTests;

	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: compiling shaders needs a real RHI."));
		return true;
	}

	const FTestPalette Palette;
	const TStrongObjectPtr<UMaterial> Material = NewBaseMaterial();
	Material->SetUsageByFlag(MATUSAGE_Nanite, true);
	Material->PreEditChange(nullptr);
	Material->PostEditChange();

	// The palette instance compiles the shaders of the material with every layer and blend of the palette in them.
	const TStrongObjectPtr<UMaterialInstanceConstant> Instance = NewTransient<UMaterialInstanceConstant>(TEXT("MI_LayerPaletteTest"));
	Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Material.Get(), false);
	Instance->bFinal = true;
	TArray<FText> PaletteErrors;
	UTEST_TRUE("the palette is declared on the instance", UE::MaterialLayers::SetMaterialLayerPalette(*Instance, Palette.Palette, PaletteErrors));

	const EShaderPlatform Platform = GMaxRHIShaderPlatform;
	FMaterialResource* const Resource = Instance->GetMaterialResource(Platform);
	UTEST_NOT_NULL("the palette instance has a material resource of its own", Resource);
	if (!Resource->IsGameThreadShaderMapComplete())
	{
		Resource->SubmitCompileJobs_GameThread(EShaderCompileJobPriority::High);
	}
	Resource->FinishCompilation();

	UTEST_EQUAL("the shaders compile", FString::Join(Resource->GetCompileErrors(), TEXT(" | ")), FString());
	FMaterialShaderMap const* const ShaderMap = Resource->GetGameThreadShaderMap();
	UTEST_NOT_NULL("the palette instance has a shader map", ShaderMap);
	UTEST_TRUE("the shader map was translated with MIR", ShaderMap->GetShaderMapId().bUsingNewHLSLGenerator);

	// The generated code includes the layer accessors, a file the shader map is keyed on through the expression.
	UTEST_TRUE("the layer accessors are an expression include of the material", Resource->GetCachedExpressionData().EditorOnlyData->ExpressionIncludeFilePaths.Contains(UE::MaterialLayers::AccessorShaderFilePath));
	UTEST_TRUE("the shader map id hashes the expression includes", ShaderMap->GetShaderMapId().ExpressionIncludesHash != 0);

	const bool bDispatch = MaterialTranslation::SupportsMaterialLayerDispatch(Platform);
	AddInfo(FString::Printf(TEXT("Compiled %d shaders for %s, %s."), ShaderMap->GetShaderNum(), *LexToString(Platform),
		bDispatch ? TEXT("with the layers of the palette") : TEXT("with no layer, the shader platform does not use bindless resources for materials")));
	UTEST_EQUAL("the slot table is in the uniform table exactly where the platform runs the palette",
		CountUniformValues(ShaderMap->GetCompilationOutput().UniformTable, EMaterialUniformValue::MaterialLayerSlotTable), bDispatch ? UE::MaterialLayers::SlotTableNumVectors : 0);

	// A compute shader evaluating the material, which runs the layers where it reaches bindless uniform buffers.
	if (!DoesPlatformSupportNanite(Platform))
	{
		AddInfo(FString::Printf(TEXT("Skipped the Nanite base pass compute shader, %s does not support Nanite."), *LexToString(Platform)));
		return true;
	}
	FShaderType const* const BasePassType = FindShaderTypeByName(FHashedName(TEXT("TBasePassCSFNoLightMapPolicy")));
	FVertexFactoryType const* const NaniteType = FVertexFactoryType::GetVFByName(FHashedName(TEXT("FNaniteVertexFactory")));
	UTEST_TRUE("the Nanite base pass compute shader exists", BasePassType && NaniteType);
	const TArray<FVertexFactoryType const*> VertexFactoryTypes = { NaniteType };
	const TArray<FShaderPipelineType const*> PipelineTypes = { nullptr };
	const TArray<FShaderType const*> ShaderTypes = { BasePassType };
	Instance->CacheGivenTypesForCooking(Platform, GetMaxSupportedFeatureLevel(Platform), EMaterialQualityLevel::Num, VertexFactoryTypes, PipelineTypes, ShaderTypes);
	FMaterialResource* const ComputeResource = Instance->GetMaterialResource(Platform);
	UTEST_NOT_NULL("the palette instance still has a material resource", ComputeResource);
	ComputeResource->FinishCompilation();
	UTEST_EQUAL("the compute shader compiles", FString::Join(ComputeResource->GetCompileErrors(), TEXT(" | ")), FString());
	FMaterialShaderTypes ComputeTypes;
	ComputeTypes.AddShaderType(BasePassType);
	UTEST_TRUE("the palette instance has the Nanite base pass compute shader", ComputeResource->HasShaders(ComputeTypes, NaniteType));
	AddInfo(FString::Printf(TEXT("Compiled the Nanite base pass compute shader, %s."), UseNaniteBindlessShading(Platform) ? TEXT("with bindless uniform buffers") : TEXT("without bindless uniform buffers")));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
