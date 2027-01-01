// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AssetRegistry/AssetData.h"
#include "Editor/IEditorEngineProvider.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "Misc/App.h"
#include "Misc/ScopeLock.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInstanceBuildData.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialFunctionMaterialLayer.h"
#include "Materials/MaterialFunctionMaterialLayerInstance.h"
#include "Materials/MaterialInstanceBuildData.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Misc/DataValidation.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace MaterialFinalTests
{
	static TStrongObjectPtr<UMaterial> CreateMaterial()
	{
		return TStrongObjectPtr<UMaterial>(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	}

	static TStrongObjectPtr<UMaterialInstanceConstant> CreateInstance(UMaterialInterface* InParent, bool bInFinal)
	{
		TStrongObjectPtr<UMaterialInstanceConstant> Instance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		Instance->Parent = InParent;
		Instance->bFinal = bInFinal;
		return Instance;
	}

	template <typename ExpressionType>
	ExpressionType* AddFunctionExpression(UMaterialFunction& InOutFunction)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&InOutFunction);
		InOutFunction.GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Function = &InOutFunction;
		return Expression;
	}

	static UMaterialExpressionConstant3Vector* AddColor(UMaterialFunction& InOutFunction, FLinearColor const& InColor)
	{
		UMaterialExpressionConstant3Vector* Constant = AddFunctionExpression<UMaterialExpressionConstant3Vector>(InOutFunction);
		Constant->Constant = InColor;
		return Constant;
	}

	/** A layer function whose single output picks one of two colours with the static switch UseRed. */
	static TStrongObjectPtr<UMaterialFunctionMaterialLayer> CreateLayerWithStaticSwitch(FGuid& OutSwitchGuid)
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer(NewObject<UMaterialFunctionMaterialLayer>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UMaterialFunctionMaterialLayer::StaticClass(), TEXT("ML_FinalTest")), RF_Transient));
		Layer->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);

		UMaterialExpressionStaticSwitchParameter* Switch = AddFunctionExpression<UMaterialExpressionStaticSwitchParameter>(*Layer);
		Switch->ParameterName = TEXT("UseRed");
		Switch->DefaultValue = false;
		Switch->UpdateParameterGuid(true, true);
		Switch->A.Connect(0, AddColor(*Layer, FLinearColor::Red));
		Switch->B.Connect(0, AddColor(*Layer, FLinearColor::Green));
		OutSwitchGuid = Switch->ExpressionGUID;

		UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(*Layer);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, Switch);
		Output->ConditionallyGenerateId(true);

		return Layer;
	}

	static TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> CreateLayerInstance(UMaterialFunctionInterface* InParent, FName InName, bool bInFinal)
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Instance(NewObject<UMaterialFunctionMaterialLayerInstance>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UMaterialFunctionMaterialLayerInstance::StaticClass(), InName), RF_Transient));
		Instance->SetParent(InParent);
		Instance->bFinal = bInFinal;
		return Instance;
	}

	/** Sets bFinal the way the details panel does, so PostEditChangeProperty sees the property. */
	static void EditFinal(UMaterialInstance& InOutInstance, bool bInFinal)
	{
		FProperty* FinalProperty = FindFProperty<FProperty>(UMaterialInstance::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialInstance, bFinal));
		InOutInstance.PreEditChange(FinalProperty);
		InOutInstance.bFinal = bInFinal;
		FPropertyChangedEvent Event(FinalProperty, EPropertyChangeType::ValueSet);
		InOutInstance.PostEditChangeProperty(Event);
	}

	/**
	 * Records the lines logged while it is registered with GLog, at any verbosity. The automation message filter
	 * downgrades expected warnings to Verbose before they reach GLog.
	 */
	class FWarningCapture : public FOutputDevice
	{
	public:
		FWarningCapture()
		{
			GLog->AddOutputDevice(this);
		}

		virtual ~FWarningCapture() override
		{
			GLog->RemoveOutputDevice(this);
		}

		virtual void Serialize(TCHAR const* InData, ELogVerbosity::Type InVerbosity, FName const& InCategory) override
		{
			// The redirector can call this from its logging thread
			FScopeLock Lock(&LinesLock);
			Lines.Add(InData);
		}

		bool AnyContains(TCHAR const* InFragment) const
		{
			GLog->Flush();
			FScopeLock Lock(&LinesLock);
			return Lines.ContainsByPredicate([InFragment](FString const& InLine) { return InLine.Contains(InFragment); });
		}

		/** True if one captured line contains both fragments, so a warning about another asset does not match. */
		bool AnyContainsBoth(TCHAR const* InFragment, TCHAR const* InOtherFragment) const
		{
			GLog->Flush();
			FScopeLock Lock(&LinesLock);
			return Lines.ContainsByPredicate([InFragment, InOtherFragment](FString const& InLine) { return InLine.Contains(InFragment) && InLine.Contains(InOtherFragment); });
		}

	private:
		mutable FCriticalSection LinesLock;
		TArray<FString> Lines;
	};

	/** SetMaterialUsage only sets usage flags in an editor that is not playing. */
	static bool CanAutoSetUsageFlags()
	{
		if (!GIsEditor || FApp::IsGame())
		{
			return false;
		}
		IEditorEngineProvider* EditorEngine = GetEditorEngineProvider();
		return !EditorEngine || !EditorEngine->IsPlayingSessionInEditor();
	}

	static TCHAR const* const FinalPermutationWarning = TEXT("so its overrides that generate shader permutations are blocked");
}

using namespace MaterialFinalTests;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMICChildCannotPermuteTest,
	"Engine.Materials.Final.MICChildCannotPermute",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMICChildCannotPermuteTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> FinalParent = CreateInstance(Material.Get(), true);
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(FinalParent.Get(), false);

	TestTrue(TEXT("The final parent reports itself final"), FinalParent->IsFinalOrHasFinalAncestor());
	TestTrue(TEXT("The final parent has no final ancestor"), FinalParent->FindFinalAncestor() == nullptr);
	TestTrue(TEXT("The child has a final ancestor"), Child->IsFinalOrHasFinalAncestor());
	TestTrue(TEXT("FindFinalAncestor returns the parent"), Child->FindFinalAncestor() == FinalParent.Get());
	TestFalse(TEXT("A child of a final instance cannot permute"), Child->GetPartial<FMaterialInstanceBuildData>().IsStaticPermutationAllowedForCandidateParent(FinalParent.Get()));
	TestTrue(TEXT("The final instance itself may still permute against its material"), FinalParent->GetPartial<FMaterialInstanceBuildData>().IsStaticPermutationAllowedForCandidateParent(Material.Get()));

	Child->ValidateStaticPermutationAllowed();
	TestTrue(TEXT("bDisallowStaticParameterPermutations is cached on the child"), Child->bDisallowStaticParameterPermutations);

	FinalParent->ValidateStaticPermutationAllowed();
	TestFalse(TEXT("bDisallowStaticParameterPermutations is clear on the final instance"), FinalParent->bDisallowStaticParameterPermutations);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMICGrandchildCannotPermuteTest,
	"Engine.Materials.Final.MICGrandchildCannotPermute",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMICGrandchildCannotPermuteTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> FinalGrandparent = CreateInstance(Material.Get(), true);
	TStrongObjectPtr<UMaterialInstanceConstant> Middle = CreateInstance(FinalGrandparent.Get(), false);
	TStrongObjectPtr<UMaterialInstanceConstant> Grandchild = CreateInstance(Middle.Get(), false);

	TestFalse(TEXT("The middle instance is not final itself"), static_cast<bool>(Middle->bFinal));
	TestTrue(TEXT("The grandchild has a final ancestor"), Grandchild->IsFinalOrHasFinalAncestor());
	TestTrue(TEXT("FindFinalInstance returns the grandparent"), Grandchild->FindFinalInstance() == FinalGrandparent.Get());
	TestFalse(TEXT("A grandchild of a final instance cannot permute"), Grandchild->GetPartial<FMaterialInstanceBuildData>().IsStaticPermutationAllowedForCandidateParent(Middle.Get()));

	Grandchild->ValidateStaticPermutationAllowed();
	TestTrue(TEXT("bDisallowStaticParameterPermutations is cached on the grandchild"), Grandchild->bDisallowStaticParameterPermutations);

	// Control: without a final ancestor a transient instance may permute
	FinalGrandparent->bFinal = false;
	Grandchild->ValidateStaticPermutationAllowed();
	TestFalse(TEXT("Clearing final lifts the restriction"), Grandchild->bDisallowStaticParameterPermutations);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMICToggleRefreshesDescendantsTest,
	"Engine.Materials.Final.MICToggleRefreshesDescendants",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMICToggleRefreshesDescendantsTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> Parent = CreateInstance(Material.Get(), false);
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(Parent.Get(), false);
	TStrongObjectPtr<UMaterialInstanceConstant> Grandchild = CreateInstance(Child.Get(), false);
	Grandchild->BasePropertyOverrides.bOverride_TwoSided = true;
	Grandchild->BasePropertyOverrides.TwoSided = true;
	Child->ValidateStaticPermutationAllowed();
	Grandchild->ValidateStaticPermutationAllowed();

	if (!TestFalse(TEXT("The child starts allowed to permute"), Child->bDisallowStaticParameterPermutations))
	{
		return false;
	}

	EditFinal(*Parent, true);
	TestTrue(TEXT("Finalising the parent disallows permutations on the loaded child"), Child->bDisallowStaticParameterPermutations);
	TestTrue(TEXT("Finalising the parent disallows permutations on the loaded grandchild"), Grandchild->bDisallowStaticParameterPermutations);
	TestFalse(TEXT("Finalising the parent stashes the loaded grandchild's override"), static_cast<bool>(Grandchild->BasePropertyOverrides.bOverride_TwoSided));
	TestTrue(TEXT("The grandchild reports the override stashed"), Grandchild->HasStashedStaticPermutationOverrides());
	TestFalse(TEXT("The grandchild renders like its parent"), Grandchild->IsTwoSided());

	EditFinal(*Parent, false);
	TestFalse(TEXT("Clearing final allows permutations on the child again"), Child->bDisallowStaticParameterPermutations);
	TestFalse(TEXT("Clearing final allows permutations on the grandchild again"), Grandchild->bDisallowStaticParameterPermutations);
	TestTrue(TEXT("Clearing final puts the grandchild's override back"), Grandchild->BasePropertyOverrides.bOverride_TwoSided && Grandchild->BasePropertyOverrides.TwoSided);
	TestFalse(TEXT("Nothing is stashed without a final ancestor"), Grandchild->HasStashedStaticPermutationOverrides());
	TestTrue(TEXT("The grandchild renders with its override again"), Grandchild->IsTwoSided());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMICChildPermutationOverridesStashedTest,
	"Engine.Materials.Final.MICChildPermutationOverridesStashed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMICChildPermutationOverridesStashedTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> FinalParent = CreateInstance(Material.Get(), true);
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(FinalParent.Get(), false);
	FinalParent->UpdateOverridableBaseProperties();

	// Permuting overrides plus one that does not change shader code
	Child->BasePropertyOverrides.bOverride_TwoSided = true;
	Child->BasePropertyOverrides.TwoSided = true;
	Child->BasePropertyOverrides.bOverride_BlendMode = true;
	Child->BasePropertyOverrides.BlendMode = BLEND_Translucent;
	Child->BasePropertyOverrides.bOverride_MaxWorldPositionOffsetDisplacement = true;
	Child->BasePropertyOverrides.MaxWorldPositionOffsetDisplacement = 5.0f;

	// As loading the child does
	TestTrue(TEXT("Enforcing the final rule changes a child with permuting overrides"), Child->EnforceFinal());
	Child->UpdateOverridableBaseProperties();

	TestTrue(TEXT("The child has a final ancestor"), Child->FindFinalAncestor() == FinalParent.Get());
	TestTrue(TEXT("The final instance has no final ancestor"), FinalParent->FindFinalAncestor() == nullptr);
	TestTrue(TEXT("An instance of a material without landscape layers can be final"), Child->CanBeFinal());
	TestFalse(TEXT("Two sided falls back to the parent"), Child->IsTwoSided());
	TestEqual(TEXT("Blend mode falls back to the parent"), Child->GetBlendMode(), FinalParent->GetBlendMode());
	TestEqual(TEXT("An override that does not change shader code still applies"), Child->GetMaxWorldPositionOffsetDisplacement(), 5.0f);
	TestFalse(TEXT("No cached base property needs a permutation"), Child->HasOverridenBaseProperties());
	TestTrue(TEXT("The child reports the overrides stashed"), Child->HasStashedStaticPermutationOverrides());
	TestFalse(TEXT("The child stores no override that needs a permutation"), Child->HasStaticPermutationOverrides());
	TestFalse(TEXT("The two sided override is not stored"), static_cast<bool>(Child->BasePropertyOverrides.bOverride_TwoSided));
	TestFalse(TEXT("The blend mode override is not stored"), static_cast<bool>(Child->BasePropertyOverrides.bOverride_BlendMode));
	TestTrue(TEXT("The override that does not change shader code is still stored"), static_cast<bool>(Child->BasePropertyOverrides.bOverride_MaxWorldPositionOffsetDisplacement));
	TestFalse(TEXT("Enforcing again changes nothing"), Child->EnforceFinal());

	// An override written past the editor's locks while others are stashed is dropped, the ones stashed are kept
	Child->BasePropertyOverrides.bOverride_bIsThinSurface = true;
	TestTrue(TEXT("Enforcing drops a new permuting override"), Child->EnforceFinal());
	TestFalse(TEXT("The new override is not stored"), static_cast<bool>(Child->BasePropertyOverrides.bOverride_bIsThinSurface));

	// Control: clearing final puts the authored overrides back
	FinalParent->bFinal = false;
	TestTrue(TEXT("Enforcing without a final ancestor puts the overrides back"), Child->EnforceFinal());
	Child->UpdateOverridableBaseProperties();
	TestTrue(TEXT("Without a final ancestor two sided is overridden"), Child->IsTwoSided());
	TestNotEqual(TEXT("Without a final ancestor blend mode is overridden"), Child->GetBlendMode(), FinalParent->GetBlendMode());
	TestFalse(TEXT("The override dropped below the final ancestor does not come back"), static_cast<bool>(Child->BasePropertyOverrides.bOverride_bIsThinSurface));
	TestEqual(TEXT("The override that does not change shader code is unchanged"), Child->GetMaxWorldPositionOffsetDisplacement(), 5.0f);
	TestFalse(TEXT("Without a final ancestor nothing is stashed"), Child->HasStashedStaticPermutationOverrides());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalPermutingOverridesClassifiedTest,
	"Engine.Materials.Final.PermutingOverridesClassified",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalPermutingOverridesClassifiedTest::RunTest(const FString& Parameters)
{
	// Walks the reflected flags, so an override added later fails here until ClearPermutingOverrides and IsPermutingOverride agree on it
	int32 NumOverrideFlags = 0;
	for (TFieldIterator<FBoolProperty> It(FMaterialInstanceBasePropertyOverrides::StaticStruct()); It; ++It)
	{
		FBoolProperty const* OverrideProperty = *It;
		FString const OverrideName = OverrideProperty->GetName();
		if (!OverrideName.StartsWith(TEXT("bOverride_")))
		{
			continue;
		}
		++NumOverrideFlags;

		const bool bPermuting = FMaterialInstanceBasePropertyOverrides::IsPermutingOverride(OverrideProperty->GetFName());
		FMaterialInstanceBasePropertyOverrides Overrides;
		OverrideProperty->SetPropertyValue_InContainer(&Overrides, true);
		TestEqual(FString::Printf(TEXT("HasPermutingOverrides agrees with IsPermutingOverride for %s"), *OverrideName), Overrides.HasPermutingOverrides(), bPermuting);

		FMaterialInstanceBasePropertyOverrides Copied;
		Copied.CopyPermutingOverrides(Overrides);
		TestEqual(FString::Printf(TEXT("CopyPermutingOverrides copies %s exactly when it is permuting"), *OverrideName), OverrideProperty->GetPropertyValue_InContainer(&Copied), bPermuting);

		Overrides.ClearPermutingOverrides();
		TestEqual(FString::Printf(TEXT("ClearPermutingOverrides clears %s exactly when it is permuting"), *OverrideName), !OverrideProperty->GetPropertyValue_InContainer(&Overrides), bPermuting);
	}
	TestTrue(TEXT("The override flags are found by reflection"), NumOverrideFlags > 0);

	// The usage flag overrides are a bitmask, not a bool
	TestTrue(TEXT("Usage flag overrides are permuting"), FMaterialInstanceBasePropertyOverrides::IsPermutingOverride(GET_MEMBER_NAME_CHECKED(FMaterialInstanceBasePropertyOverrides, bOverride_UsageFlags)));
	FMaterialInstanceBasePropertyOverrides UsageOverrides;
	UsageOverrides.bOverride_UsageFlags = (1u << MATUSAGE_StaticMesh);
	FMaterialInstanceBasePropertyOverrides CopiedUsageOverrides;
	CopiedUsageOverrides.CopyPermutingOverrides(UsageOverrides);
	TestEqual(TEXT("CopyPermutingOverrides copies the usage flag overrides"), CopiedUsageOverrides.bOverride_UsageFlags, UsageOverrides.bOverride_UsageFlags);
	UsageOverrides.ClearPermutingOverrides();
	TestEqual(TEXT("ClearPermutingOverrides clears the usage flag overrides"), UsageOverrides.bOverride_UsageFlags, 0u);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCopyLayeredUniformsTest,
	"Engine.Materials.LayerStack.CopyUniformParameters",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialCopyLayeredUniformsTest::RunTest(const FString& Parameters)
{
	FGuid SwitchGuid;
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayerWithStaticSwitch(SwitchGuid);
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> OtherLayer = CreateLayerWithStaticSwitch(SwitchGuid);
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> Parent = CreateInstance(Material.Get(), false);
	FMaterialLayersFunctions Stack;
	Stack.AddDefaultBackgroundLayer();
	Stack.Layers[0] = Layer.Get();
	Stack.Layers[Stack.AppendBlendedLayer()] = Layer.Get();
	Stack.Layers[Stack.AppendBlendedLayer()] = Layer.Get();
	Stack.Layers[Stack.AppendBlendedLayer()] = OtherLayer.Get();
	Parent->GetPartial<FMaterialInstanceBuildData>().SetMaterialLayers(Stack);
	Parent->UpdateCachedData();

	// A three-cycle distinguishes the child-to-parent map from its inverse.
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(Parent.Get(), false);
	for (EMaterialLayerLinkState& State : Stack.EditorOnly.LayerLinkStates)
	{
		State = EMaterialLayerLinkState::LinkedToParent;
	}
	Stack.MoveBlendedLayer(2, 3);
	Stack.MoveBlendedLayer(1, 2);
	Child->GetPartial<FMaterialInstanceBuildData>().SetMaterialLayers(Stack);
	Child->UpdateCachedData();
	const TArray<int32> ExpectedRemap = { 0, 3, 1, 2 };
	if (!TestTrue(TEXT("Child links to the reordered parent layers"), Child->GetCachedInstanceData().ParentLayerIndexRemap == ExpectedRemap))
	{
		return false;
	}

	const auto LayerKey = [](int32 Index) { return FMaterialParameterInfo(TEXT("Weight"), EMaterialParameterAssociation::LayerParameter, Index); };
	const auto BlendKey = [](int32 Index) { return FMaterialParameterInfo(TEXT("Weight"), EMaterialParameterAssociation::BlendParameter, Index); };
	const FMaterialParameterInfo Global(TEXT("Weight"));
	FMaterialInstanceConstantBuildData& Overrides = Parent->GetPartial<FMaterialInstanceConstantBuildData>();
	Overrides.SetScalarParameterValueEditorOnly(Global, 1.0f);
	Overrides.SetScalarParameterValueEditorOnly(LayerKey(1), 11.0f);
	Overrides.SetScalarParameterValueEditorOnly(LayerKey(2), 12.0f);
	Overrides.SetScalarParameterValueEditorOnly(LayerKey(3), 13.0f);
	Overrides.SetScalarParameterValueEditorOnly(BlendKey(0), 20.0f);
	Overrides.SetScalarParameterValueEditorOnly(BlendKey(2), 22.0f);
	Child->GetPartial<FMaterialInstanceConstantBuildData>().SetScalarParameterValueEditorOnly(LayerKey(1), 99.0f);

	TStrongObjectPtr<UMaterialInstanceDynamic> Target(UMaterialInstanceDynamic::Create(Child.Get(), GetTransientPackage()));
	Target->CopyMaterialUniformParameters(Child.Get());
	TestEqual(TEXT("Exactly one override per identity"), Target->ScalarParameterValues.Num(), 6);
	const auto CheckScalar = [this, &Target](const FMaterialParameterInfo& Key, float Expected)
	{
		const FScalarParameterValue* Value = Target->ScalarParameterValues.FindByPredicate(
			[&Key](const FScalarParameterValue& Candidate) { return Candidate.ParameterInfo == Key; });
		if (TestNotNull(Key.ToString(), Value))
		{
			TestEqual(Key.ToString(), Value->ParameterValue, Expected);
		}
	};
	CheckScalar(Global, 1.0f);
	CheckScalar(LayerKey(1), 99.0f);
	CheckScalar(LayerKey(2), 11.0f);
	CheckScalar(LayerKey(3), 12.0f);
	CheckScalar(BlendKey(0), 22.0f);
	CheckScalar(BlendKey(1), 20.0f);

	// Copy back into the original order. The child override belongs to parent layer 3.
	Target.Reset(UMaterialInstanceDynamic::Create(Parent.Get(), GetTransientPackage()));
	Target->CopyMaterialUniformParameters(Child.Get());
	TestEqual(TEXT("Original stack keeps all linked overrides"), Target->ScalarParameterValues.Num(), 6);
	CheckScalar(Global, 1.0f);
	CheckScalar(LayerKey(1), 11.0f);
	CheckScalar(LayerKey(2), 12.0f);
	CheckScalar(LayerKey(3), 99.0f);
	CheckScalar(BlendKey(0), 20.0f);
	CheckScalar(BlendKey(2), 22.0f);

	// Matching slots on an unrelated material are not evidence of shared layer identity.
	TStrongObjectPtr<UMaterial> OtherMaterial = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> Unrelated = CreateInstance(OtherMaterial.Get(), false);
	FMaterialLayersFunctions OtherStack;
	OtherStack.AddDefaultBackgroundLayer();
	OtherStack.Layers[0] = OtherLayer.Get();
	for (int32 Index = 0; Index < 3; ++Index)
	{
		OtherStack.Layers[OtherStack.AppendBlendedLayer()] = Layer.Get();
	}
	Unrelated->GetPartial<FMaterialInstanceBuildData>().SetMaterialLayers(OtherStack);
	Unrelated->UpdateCachedData();
	Target.Reset(UMaterialInstanceDynamic::Create(Unrelated.Get(), GetTransientPackage()));
	Target->CopyMaterialUniformParameters(Child.Get());
	TestEqual(TEXT("Unrelated stacks preserve historical name lookup"), Target->ScalarParameterValues.Num(), 1);
	CheckScalar(Global, 99.0f);

	// One missing link invalidates the whole copy, even with a shared instance.
	TStrongObjectPtr<UMaterialInstanceConstant> Sibling = CreateInstance(Parent.Get(), false);
	Stack.EditorOnly.LayerLinkStates[1] = EMaterialLayerLinkState::UnlinkedFromParent;
	Sibling->GetPartial<FMaterialInstanceBuildData>().SetMaterialLayers(Stack);
	Sibling->UpdateCachedData();
	const TArray<int32>& PartialMap = Sibling->GetCachedInstanceData().ParentLayerIndexRemap;
	if (!TestTrue(TEXT("Sibling has a missing link"), PartialMap.Num() == 4 && PartialMap[1] == INDEX_NONE))
	{
		return false;
	}
	Target.Reset(UMaterialInstanceDynamic::Create(Sibling.Get(), GetTransientPackage()));
	Target->CopyMaterialUniformParameters(Child.Get());
	TestEqual(TEXT("Partial links preserve historical name lookup"), Target->ScalarParameterValues.Num(), 1);
	CheckScalar(Global, 99.0f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalLayerStackStashedTest,
	"Engine.Materials.Final.LayerStackStashed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalLayerStackStashedTest::RunTest(const FString& Parameters)
{
	FGuid SwitchGuid;
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayerWithStaticSwitch(SwitchGuid);
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> Parent = CreateInstance(Material.Get(), false);

	FMaterialLayersFunctions ParentLayers;
	ParentLayers.AddDefaultBackgroundLayer();
	ParentLayers.AppendBlendedLayer();
	ParentLayers.AppendBlendedLayer();
	for (TObjectPtr<UMaterialFunctionInterface>& LayerFunction : ParentLayers.Layers)
	{
		LayerFunction = Layer.Get();
	}
	// Stack equality ignores layer guids, so the blended layers differ or reordering them is not seen as a change
	FGuid OtherSwitchGuid;
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> OtherLayer = CreateLayerWithStaticSwitch(OtherSwitchGuid);
	ParentLayers.Layers[2] = OtherLayer.Get();
	Parent->GetPartial<FMaterialInstanceBuildData>().SetMaterialLayers(ParentLayers);

	// Authored before the parent is final: the parent's layers reordered, plus a layer only the child has
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(Parent.Get(), false);
	FMaterialLayersFunctions ChildLayers = ParentLayers;
	// As the editor builds a child's stack, or resolving it against the parent adds the parent's layers again
	for (EMaterialLayerLinkState& LinkState : ChildLayers.EditorOnly.LayerLinkStates)
	{
		LinkState = EMaterialLayerLinkState::LinkedToParent;
	}
	ChildLayers.MoveBlendedLayer(1, 2);
	ChildLayers.Layers[ChildLayers.AppendBlendedLayer()] = Layer.Get();
	Child->GetPartial<FMaterialInstanceBuildData>().SetMaterialLayers(ChildLayers);

	const FMaterialParameterInfo ValueOnMovedLayer(TEXT("LayerScalar"), EMaterialParameterAssociation::LayerParameter, 2);
	const FMaterialParameterInfo ValueOnOwnLayer(TEXT("LayerScalar"), EMaterialParameterAssociation::LayerParameter, 3);
	Child->GetPartial<FMaterialInstanceConstantBuildData>().SetScalarParameterValueEditorOnly(ValueOnMovedLayer, 0.7f);
	Child->GetPartial<FMaterialInstanceConstantBuildData>().SetScalarParameterValueEditorOnly(ValueOnOwnLayer, 0.3f);

	// A grandchild that only inherits the child's stack, with a value on the same layer
	TStrongObjectPtr<UMaterialInstanceConstant> Grandchild = CreateInstance(Child.Get(), false);
	Grandchild->GetPartial<FMaterialInstanceConstantBuildData>().SetScalarParameterValueEditorOnly(ValueOnMovedLayer, 0.5f);

	Parent->bFinal = true;
	TestTrue(TEXT("Enforcing the final rule changes a child with its own layer stack"), Child->EnforceFinal());
	TestFalse(TEXT("The child stores no layer stack"), Child->GetStaticParameters().bHasMaterialLayers);
	TestTrue(TEXT("The child reports the stack stashed"), Child->HasStashedStaticPermutationOverrides());
	{
		FMaterialLayersFunctions RenderedLayers;
		TestTrue(TEXT("The child inherits a layer stack"), Child->GetMaterialLayers(RenderedLayers));
		TestEqual(TEXT("The child renders with the final ancestor's stack"), RenderedLayers.Layers.Num(), ParentLayers.Layers.Num());
	}
	{
		// The child's layer 2 is the final ancestor's layer 1
		FMaterialParameterMetadata Meta;
		if (TestTrue(TEXT("The value follows its layer to the final ancestor's stack"), Child->GetParameterOverrideValue(EMaterialParameterType::Scalar, FMaterialParameterInfo(TEXT("LayerScalar"), EMaterialParameterAssociation::LayerParameter, 1), Meta)))
		{
			TestEqual(TEXT("The value is unchanged"), Meta.Value.AsScalar(), 0.7f);
		}
	}
	{
		FMaterialParameterMetadata Meta;
		TestFalse(TEXT("No value is left on the index the layer had in the child's stack"), Child->GetParameterOverrideValue(EMaterialParameterType::Scalar, ValueOnMovedLayer, Meta));
		TestFalse(TEXT("The value of the layer only the child has is stashed"), Child->GetParameterOverrideValue(EMaterialParameterType::Scalar, ValueOnOwnLayer, Meta));
	}
	TestFalse(TEXT("Enforcing again changes nothing"), Child->EnforceFinal());

	// The grandchild now inherits the final ancestor's stack, its value was keyed by the child's
	TestTrue(TEXT("Enforcing rekeys the values of a grandchild that inherits its stack"), Grandchild->EnforceFinal());
	TestFalse(TEXT("The grandchild has nothing stashed"), Grandchild->HasStashedStaticPermutationOverrides());
	{
		FMaterialParameterMetadata Meta;
		if (TestTrue(TEXT("The grandchild's value follows its layer to the final ancestor's stack"), Grandchild->GetParameterOverrideValue(EMaterialParameterType::Scalar, FMaterialParameterInfo(TEXT("LayerScalar"), EMaterialParameterAssociation::LayerParameter, 1), Meta)))
		{
			TestEqual(TEXT("The grandchild's value is unchanged"), Meta.Value.AsScalar(), 0.5f);
		}
	}
	TestFalse(TEXT("Enforcing the grandchild again changes nothing"), Grandchild->EnforceFinal());
	{
		FMaterialLayersFunctions RenderedLayers;
		TestTrue(TEXT("The grandchild inherits a layer stack"), Grandchild->GetMaterialLayers(RenderedLayers));
		TestEqual(TEXT("The grandchild renders with the final ancestor's stack"), RenderedLayers.Layers.Num(), ParentLayers.Layers.Num());
	}

	// The final ancestor reorders its stack while the child's is stashed, the child's value follows its layer again
	FMaterialLayersFunctions ReorderedParentLayers = ParentLayers;
	ReorderedParentLayers.MoveBlendedLayer(1, 2);
	Parent->GetPartial<FMaterialInstanceBuildData>().SetMaterialLayers(ReorderedParentLayers);
	TestTrue(TEXT("Enforcing after the inherited stack changed rekeys the child's values"), Child->EnforceFinal());
	{
		FMaterialParameterMetadata Meta;
		if (TestTrue(TEXT("The value follows its layer to its new index in the final ancestor's stack"), Child->GetParameterOverrideValue(EMaterialParameterType::Scalar, FMaterialParameterInfo(TEXT("LayerScalar"), EMaterialParameterAssociation::LayerParameter, 2), Meta)))
		{
			TestEqual(TEXT("The value is unchanged"), Meta.Value.AsScalar(), 0.7f);
		}
		TestFalse(TEXT("No value is left on the index the layer had before"), Child->GetParameterOverrideValue(EMaterialParameterType::Scalar, FMaterialParameterInfo(TEXT("LayerScalar"), EMaterialParameterAssociation::LayerParameter, 1), Meta));
	}
	TestFalse(TEXT("Enforcing again changes nothing"), Child->EnforceFinal());

	// Control: clearing final puts the stack and the values back where they were authored
	Parent->bFinal = false;
	TestTrue(TEXT("Enforcing without a final ancestor puts the stack back"), Child->EnforceFinal());
	TestTrue(TEXT("Enforcing the grandchild rekeys its value to the child's stack again"), Grandchild->EnforceFinal());
	{
		FMaterialParameterMetadata Meta;
		if (TestTrue(TEXT("The grandchild's value is back on the index its layer has in the child's stack"), Grandchild->GetParameterOverrideValue(EMaterialParameterType::Scalar, ValueOnMovedLayer, Meta)))
		{
			TestEqual(TEXT("The grandchild's value is unchanged"), Meta.Value.AsScalar(), 0.5f);
		}
	}
	TestFalse(TEXT("Enforcing the grandchild again changes nothing"), Grandchild->EnforceFinal());
	TestTrue(TEXT("The child stores its layer stack again"), Child->GetStaticParameters().bHasMaterialLayers);
	TestFalse(TEXT("Nothing is stashed without a final ancestor"), Child->HasStashedStaticPermutationOverrides());
	{
		FMaterialLayersFunctions RestoredLayers;
		TestTrue(TEXT("The child has a layer stack"), Child->GetMaterialLayers(RestoredLayers));
		TestEqual(TEXT("The child's own stack is back"), RestoredLayers.Layers.Num(), ChildLayers.Layers.Num());
		TestTrue(TEXT("The layer guids are those the child authored"), RestoredLayers.EditorOnly.LayerGuids == ChildLayers.EditorOnly.LayerGuids);
	}
	{
		FMaterialParameterMetadata Meta;
		if (TestTrue(TEXT("The value is back on the index its layer has in the child's stack"), Child->GetParameterOverrideValue(EMaterialParameterType::Scalar, ValueOnMovedLayer, Meta)))
		{
			TestEqual(TEXT("The value is unchanged"), Meta.Value.AsScalar(), 0.7f);
		}
	}
	{
		FMaterialParameterMetadata Meta;
		if (TestTrue(TEXT("The value of the layer only the child has is back"), Child->GetParameterOverrideValue(EMaterialParameterType::Scalar, ValueOnOwnLayer, Meta)))
		{
			TestEqual(TEXT("The value is unchanged"), Meta.Value.AsScalar(), 0.3f);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalStaticMeshUsagePreviewTest,
	"Engine.Materials.Final.StaticMeshUsagePreview",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalStaticMeshUsagePreviewTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	// New materials have static mesh usage, the preview's override would then change nothing
	Material->SetUsageByFlag(MATUSAGE_StaticMesh, false);
	TStrongObjectPtr<UMaterialInstanceConstant> FinalParent = CreateInstance(Material.Get(), true);
	FinalParent->UpdateOverridableBaseProperties();
	const uint32 StaticMeshBit = 1u << MATUSAGE_StaticMesh;
	if ((FinalParent->GetUsageFlags() & StaticMeshBit) != 0)
	{
		AddInfo(TEXT("The test material already has static mesh usage, nothing to check."));
		return true;
	}

	// Set up like the thumbnail renderer and the material instance editor preview
	TStrongObjectPtr<UMaterialInstanceConstant> Preview = CreateInstance(FinalParent.Get(), false);
	Preview->bIsStaticMeshUsagePreview = true;
	Preview->BasePropertyOverrides.bOverride_UsageFlags = StaticMeshBit;
	Preview->BasePropertyOverrides.UsageFlags = StaticMeshBit;
	TestFalse(TEXT("The final rule is not enforced on the preview"), Preview->EnforceFinal());
	Preview->UpdateOverridableBaseProperties();

	TestTrue(TEXT("The preview is below a final ancestor"), Preview->FindFinalAncestor() == FinalParent.Get());
	TestTrue(TEXT("The preview keeps its static mesh usage override"), (Preview->GetUsageFlags() & StaticMeshBit) != 0);
	TestFalse(TEXT("Nothing of the preview is stashed"), Preview->HasStashedStaticPermutationOverrides());

	// Control: an ordinary instance below the final ancestor loses the same usage override
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(FinalParent.Get(), false);
	Child->BasePropertyOverrides.bOverride_UsageFlags = StaticMeshBit;
	Child->BasePropertyOverrides.UsageFlags = StaticMeshBit;
	TestTrue(TEXT("The final rule is enforced on an ordinary child"), Child->EnforceFinal());
	Child->UpdateOverridableBaseProperties();
	TestFalse(TEXT("An ordinary child's static mesh usage override is stashed"), (Child->GetUsageFlags() & StaticMeshBit) != 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMICDataValidationTest,
	"Engine.Materials.Final.MICDataValidation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMICDataValidationTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> FinalParent = CreateInstance(Material.Get(), true);
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(FinalParent.Get(), false);

	{
		FDataValidationContext Context;
		TestNotEqual(TEXT("A child without a permutation is not invalid"), Child->IsDataValid(Context), EDataValidationResult::Invalid);
		TestEqual(TEXT("A child without a permutation reports no error"), Context.GetNumErrors(), 0u);
	}

	// An override made before the parent was finalised
	Child->BasePropertyOverrides.bOverride_TwoSided = true;
	Child->BasePropertyOverrides.TwoSided = true;
	Child->EnforceFinal();
	Child->UpdateOverridableBaseProperties();
	{
		FDataValidationContext Context;
		TestEqual(TEXT("A child with a permutation under a final parent is invalid"), Child->IsDataValid(Context), EDataValidationResult::Invalid);
		TestEqual(TEXT("A child with a permutation under a final parent reports one error"), Context.GetNumErrors(), 1u);
	}

	// Control: the final instance may have its own permutation
	FinalParent->BasePropertyOverrides.bOverride_TwoSided = true;
	FinalParent->BasePropertyOverrides.TwoSided = true;
	FinalParent->UpdateOverridableBaseProperties();
	{
		FDataValidationContext Context;
		TestNotEqual(TEXT("A final instance with a permutation is not invalid"), FinalParent->IsDataValid(Context), EDataValidationResult::Invalid);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalTransientMICDoesNotWarnTest,
	"Engine.Materials.Final.TransientMICDoesNotWarn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalTransientMICDoesNotWarnTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> FinalParent = CreateInstance(Material.Get(), true);

	// A transient instance with a permutation override, like the material instance editor preview with usage flag overrides
	TStrongObjectPtr<UMaterialInstanceConstant> Preview = CreateInstance(FinalParent.Get(), false);
	Preview->BasePropertyOverrides.bOverride_TwoSided = true;
	Preview->BasePropertyOverrides.TwoSided = true;
	Preview->UpdateOverridableBaseProperties();
	{
		FWarningCapture Capture;
		Preview->ValidateStaticPermutationAllowed();
		TestTrue(TEXT("A transient instance under a final parent is disallowed"), Preview->bDisallowStaticParameterPermutations);
		TestFalse(TEXT("A transient instance does not warn"), Capture.AnyContainsBoth(FinalPermutationWarning, *Preview->GetPathName()));
	}

	// Control: the same setup in a non-transient package takes the warning path
	UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/MaterialFinalTest_%s"), *FGuid::NewGuid().ToString()));
	TStrongObjectPtr<UMaterialInstanceConstant> Saved(NewObject<UMaterialInstanceConstant>(Package, NAME_None, RF_Transient));
	Saved->Parent = FinalParent.Get();
	Saved->BasePropertyOverrides.bOverride_TwoSided = true;
	Saved->BasePropertyOverrides.TwoSided = true;
	Saved->EnforceFinal();
	Saved->UpdateOverridableBaseProperties();
	AddExpectedMessagePlain(FinalPermutationWarning, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	{
		FWarningCapture Capture;
		Saved->ValidateStaticPermutationAllowed();
		TestTrue(TEXT("A non-transient instance under a final parent is disallowed"), Saved->bDisallowStaticParameterPermutations);
		TestTrue(TEXT("A non-transient instance warns"), Capture.AnyContainsBoth(FinalPermutationWarning, *Saved->GetPathName()));
		TestTrue(TEXT("The warning names the final ancestor"), Capture.AnyContainsBoth(FinalPermutationWarning, *FinalParent->GetPathName()));
	}
	Saved.Reset();
	Package->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMICRegistryTagsTest,
	"Engine.Materials.Final.MICRegistryTags",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMICRegistryTagsTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> FinalInstance = CreateInstance(Material.Get(), true);
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(FinalInstance.Get(), false);

	FAssetData const FinalData(FinalInstance.Get());
	FAssetData const ChildData(Child.Get());

	FString Value;
	TestTrue(TEXT("Final instance has the bFinal tag"), FinalData.GetTagValue(TEXT("bFinal"), Value));
	TestEqual(TEXT("Final instance bFinal tag"), Value, FString(TEXT("True")));
	TestFalse(TEXT("A non-final child has no bFinal tag (absent means false)"), ChildData.GetTagValue(TEXT("bFinal"), Value));

	// Written whether true or false, so a missing tag means the asset predates it
	if (TestTrue(TEXT("A child without overrides has the HasStaticPermutationOverrides tag"), ChildData.GetTagValue(TEXT("HasStaticPermutationOverrides"), Value)))
	{
		TestEqual(TEXT("A child without overrides has no static permutation overrides"), Value, FString(TEXT("False")));
	}

	// Stashed under the final parent, the tag still reports the authored override
	Child->BasePropertyOverrides.bOverride_TwoSided = true;
	Child->EnforceFinal();
	FAssetData const OverridingChildData(Child.Get());
	if (TestTrue(TEXT("An overriding child has the HasStaticPermutationOverrides tag"), OverridingChildData.GetTagValue(TEXT("HasStaticPermutationOverrides"), Value)))
	{
		TestEqual(TEXT("A permuting override stashed is reported"), Value, FString(TEXT("True")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMICClearStashedOverridesTest,
	"Engine.Materials.Final.MICClearStashedOverrides",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMICClearStashedOverridesTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> FinalParent = CreateInstance(Material.Get(), true);
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(FinalParent.Get(), false);
	FinalParent->UpdateOverridableBaseProperties();

	Child->BasePropertyOverrides.bOverride_TwoSided = true;
	Child->BasePropertyOverrides.TwoSided = true;
	Child->BasePropertyOverrides.bOverride_BlendMode = true;
	Child->BasePropertyOverrides.BlendMode = BLEND_Translucent;
	Child->BasePropertyOverrides.bOverride_UsageFlags = (1u << MATUSAGE_StaticMesh);
	Child->BasePropertyOverrides.bOverride_MaxWorldPositionOffsetDisplacement = true;
	Child->BasePropertyOverrides.MaxWorldPositionOffsetDisplacement = 5.0f;
	Child->EnforceFinal();
	Child->UpdateOverridableBaseProperties();

	if (!TestTrue(TEXT("The child starts with overrides stashed"), Child->HasStashedStaticPermutationOverrides()))
	{
		return false;
	}

	TestTrue(TEXT("Clearing reports that it cleared something"), Child->GetPartial<FMaterialInstanceBuildData>().ClearStashedStaticPermutationOverrides());
	TestFalse(TEXT("Nothing is stashed after clearing"), Child->HasStashedStaticPermutationOverrides());
	TestTrue(TEXT("An override that does not change shader code is kept"), static_cast<bool>(Child->BasePropertyOverrides.bOverride_MaxWorldPositionOffsetDisplacement));
	TestEqual(TEXT("The kept override still applies"), Child->GetMaxWorldPositionOffsetDisplacement(), 5.0f);
	TestFalse(TEXT("A second clear has nothing to do"), Child->GetPartial<FMaterialInstanceBuildData>().ClearStashedStaticPermutationOverrides());

	// Cleared overrides do not come back with the final ancestor gone
	FinalParent->bFinal = false;
	TestFalse(TEXT("Nothing is put back after clearing"), Child->EnforceFinal());
	TestFalse(TEXT("The two sided override is gone"), static_cast<bool>(Child->BasePropertyOverrides.bOverride_TwoSided));
	TestFalse(TEXT("The blend mode override is gone"), static_cast<bool>(Child->BasePropertyOverrides.bOverride_BlendMode));
	TestEqual(TEXT("The usage flag overrides are gone"), Child->BasePropertyOverrides.bOverride_UsageFlags, 0u);

	// Control: overrides that are not stashed are left alone
	TStrongObjectPtr<UMaterialInstanceConstant> Unrestricted = CreateInstance(Material.Get(), false);
	Unrestricted->BasePropertyOverrides.bOverride_TwoSided = true;
	TestFalse(TEXT("Without a final ancestor there is nothing to clear"), Unrestricted->GetPartial<FMaterialInstanceBuildData>().ClearStashedStaticPermutationOverrides());
	TestTrue(TEXT("Without a final ancestor the override is kept"), static_cast<bool>(Unrestricted->BasePropertyOverrides.bOverride_TwoSided));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMICBuildDataHelpersTest,
	"Engine.Materials.Final.MICBuildDataHelpers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMICBuildDataHelpersTest::RunTest(const FString& Parameters)
{
	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	TStrongObjectPtr<UMaterialInstanceConstant> Parent = CreateInstance(Material.Get(), false);
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(Parent.Get(), false);
	FMaterialInstanceBuildData& ParentData = Parent->GetPartial<FMaterialInstanceBuildData>();
	FMaterialInstanceBuildData& ChildData = Child->GetPartial<FMaterialInstanceBuildData>();

	// Enumeration objects are looked up the parent chain
	ParentData.EnumerationObjects.Add(TSoftObjectPtr<UObject>(Material.Get()));
	TestTrue(TEXT("A child without its own enumeration object finds its parent's"), ChildData.GetEnumerationObject(0).Get() == Material.Get());
	TestTrue(TEXT("An index no instance in the chain has is null"), ChildData.GetEnumerationObject(1).IsNull());

	// Setting bFinal without a property change event leaves the descendants until they are refreshed
	const FMaterialParameterInfo SwitchInfo(TEXT("UseRed"));
	ChildData.SetStaticSwitchParameterValueEditorOnly(SwitchInfo, true);
	Child->BasePropertyOverrides.bOverride_TwoSided = true;
	Child->BasePropertyOverrides.TwoSided = true;
	Parent->bFinal = true;
	TestFalse(TEXT("Nothing is stashed before the refresh"), Child->HasStashedStaticPermutationOverrides());
	ParentData.RefreshDescendantsAfterFinalChange();
	TestTrue(TEXT("The refresh stashes the child's permuting overrides"), Child->HasStashedStaticPermutationOverrides());
	TestTrue(TEXT("The stashed switch is reported"), ChildData.IsStaticParameterStashedForFinal(SwitchInfo));
	TestFalse(TEXT("Another parameter is not reported as stashed"), ChildData.IsStaticParameterStashedForFinal(FMaterialParameterInfo(TEXT("Other"))));

	// The material has no parameter expressions, so no name changes and the stash stays
	ChildData.UpdateParameterNames();
	TestTrue(TEXT("Refreshing parameter names keeps the stash"), ChildData.IsStaticParameterStashedForFinal(SwitchInfo));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMFIDescendantOverridesStashedTest,
	"Engine.Materials.Final.MFIDescendantOverridesStashed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMFIDescendantOverridesStashedTest::RunTest(const FString& Parameters)
{
	FGuid SwitchGuid;
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayerWithStaticSwitch(SwitchGuid);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> FinalInstance = CreateLayerInstance(Layer.Get(), TEXT("MLI_FinalTest_Final"), true);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Middle = CreateLayerInstance(FinalInstance.Get(), TEXT("MLI_FinalTest_Middle"), false);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Child = CreateLayerInstance(Middle.Get(), TEXT("MLI_FinalTest_Child"), false);

	const FMaterialFunctionInstanceBuildData& FinalData = FinalInstance->GetPartial<FMaterialFunctionInstanceBuildData>();
	FMaterialFunctionInstanceBuildData& ChildData = Child->GetPartial<FMaterialFunctionInstanceBuildData>();
	const FMaterialFunctionInterfaceEditorFunctions& ChildEditorFunctions = Child->GetPartial<FMaterialFunctionInterfaceEditorFunctions>();
	TestTrue(TEXT("The final instance reports itself final"), FinalData.IsFinalOrHasFinalAncestor());
	TestNull(TEXT("The final instance has no final ancestor"), FinalData.FindFinalAncestor());
	TestTrue(TEXT("The direct child finds the final instance"), Middle->GetPartial<FMaterialFunctionInstanceBuildData>().FindFinalAncestor() == FinalInstance.Get());
	TestTrue(TEXT("The grandchild finds the final instance"), ChildData.FindFinalAncestor() == FinalInstance.Get());

	{
		FDataValidationContext Context;
		TestNotEqual(TEXT("A descendant without static overrides is not invalid"), Child->IsDataValid(Context), EDataValidationResult::Invalid);
	}

	// As loading the child does
	Child->StaticSwitchParameterValues.Emplace(FMaterialParameterInfo(TEXT("UseRed")), true, true, SwitchGuid);
	TestTrue(TEXT("The child has static overrides"), ChildData.HasStaticPermutationOverrides());
	TestTrue(TEXT("Enforcing the final rule changes a child with static overrides"), ChildData.EnforceFinal());
	TestFalse(TEXT("The child stores no static override"), ChildData.HasStaticPermutationOverrides());
	TestTrue(TEXT("The child reports the override stashed"), ChildData.HasStashedStaticPermutationOverrides());
	TestFalse(TEXT("Enforcing again changes nothing"), ChildData.EnforceFinal());
	TestTrue(TEXT("The switch is reported as stashed"), ChildData.IsStaticParameterStashedForFinal(TEXT("UseRed")));
	TestFalse(TEXT("Another parameter is not reported as stashed"), ChildData.IsStaticParameterStashedForFinal(TEXT("Other")));
	{
		FMaterialParameterMetadata Meta;
		TestFalse(TEXT("The child's static override does not apply under a final ancestor"), ChildEditorFunctions.GetParameterOverrideValue(EMaterialParameterType::StaticSwitch, TEXT("UseRed"), Meta));
	}
	{
		FDataValidationContext Context;
		TestEqual(TEXT("A descendant with static overrides under a final instance is invalid"), Child->IsDataValid(Context), EDataValidationResult::Invalid);
		TestEqual(TEXT("A descendant with static overrides reports one error"), Context.GetNumErrors(), 1u);
	}

	// The final instance's own static state applies to its descendants
	FinalInstance->StaticSwitchParameterValues.Emplace(FMaterialParameterInfo(TEXT("UseRed")), false, true, SwitchGuid);
	{
		FMaterialParameterMetadata Meta;
		if (TestTrue(TEXT("The final ancestor's static override applies to the child"), ChildEditorFunctions.GetParameterOverrideValue(EMaterialParameterType::StaticSwitch, TEXT("UseRed"), Meta)))
		{
			TestFalse(TEXT("The child resolves the final ancestor's value"), Meta.Value.AsStaticSwitch());
		}
	}

	// Control: clearing final lifts the restriction
	FinalInstance->bFinal = false;
	TestNull(TEXT("The child has no final ancestor"), ChildData.FindFinalAncestor());
	TestTrue(TEXT("Enforcing without a final ancestor puts the override back"), ChildData.EnforceFinal());
	TestFalse(TEXT("Without a final ancestor nothing is stashed"), ChildData.HasStashedStaticPermutationOverrides());
	{
		FMaterialParameterMetadata Meta;
		if (TestTrue(TEXT("Without a final ancestor the child's static override applies"), ChildEditorFunctions.GetParameterOverrideValue(EMaterialParameterType::StaticSwitch, TEXT("UseRed"), Meta)))
		{
			TestTrue(TEXT("The child resolves its own value"), Meta.Value.AsStaticSwitch());
		}
	}
	{
		FDataValidationContext Context;
		TestNotEqual(TEXT("Without a final ancestor the overrides are valid"), Child->IsDataValid(Context), EDataValidationResult::Invalid);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMFINonOverrideEntriesAllowedTest,
	"Engine.Materials.Final.MFINonOverrideEntriesAllowed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMFINonOverrideEntriesAllowedTest::RunTest(const FString& Parameters)
{
	FGuid SwitchGuid;
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayerWithStaticSwitch(SwitchGuid);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> FinalInstance = CreateLayerInstance(Layer.Get(), TEXT("MLI_FinalNoOverride_Final"), true);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Child = CreateLayerInstance(FinalInstance.Get(), TEXT("MLI_FinalNoOverride_Child"), false);
	Child->StaticSwitchParameterValues.Emplace(FMaterialParameterInfo(TEXT("UseRed")), true, false, SwitchGuid);
	Child->StaticComponentMaskParameterValues.Emplace(FMaterialParameterInfo(TEXT("Mask")), true, false, false, false, false, FGuid::NewGuid());

	TestFalse(TEXT("Entries without bOverride are not static overrides"), Child->GetPartial<FMaterialFunctionInstanceBuildData>().HasStaticPermutationOverrides());

	FDataValidationContext Context;
	TestNotEqual(TEXT("Entries without bOverride are valid under a final instance"), Child->IsDataValid(Context), EDataValidationResult::Invalid);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMFIRegistryTagsTest,
	"Engine.Materials.Final.MFIRegistryTags",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMFIRegistryTagsTest::RunTest(const FString& Parameters)
{
	FGuid SwitchGuid;
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayerWithStaticSwitch(SwitchGuid);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> FinalInstance = CreateLayerInstance(Layer.Get(), TEXT("MLI_FinalTags_Final"), true);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Child = CreateLayerInstance(FinalInstance.Get(), TEXT("MLI_FinalTags_Child"), false);

	FAssetData const FinalData(FinalInstance.Get());
	FAssetData const ChildData(Child.Get());

	FString Value;
	TestTrue(TEXT("Final instance has the bFinal tag"), FinalData.GetTagValue(TEXT("bFinal"), Value));
	TestEqual(TEXT("Final instance bFinal tag"), Value, FString(TEXT("True")));
	TestFalse(TEXT("A non-final child has no bFinal tag (absent means false)"), ChildData.GetTagValue(TEXT("bFinal"), Value));

	// Written whether true or false, so a missing tag means the asset predates it
	if (TestTrue(TEXT("A child without overrides has the HasStaticPermutationOverrides tag"), ChildData.GetTagValue(TEXT("HasStaticPermutationOverrides"), Value)))
	{
		TestEqual(TEXT("A child without overrides has no static permutation overrides"), Value, FString(TEXT("False")));
	}

	// Stashed under the final parent, the tag still reports the authored override
	Child->StaticSwitchParameterValues.Emplace(FMaterialParameterInfo(TEXT("UseRed")), true, true, SwitchGuid);
	Child->GetPartial<FMaterialFunctionInstanceBuildData>().EnforceFinal();
	FAssetData const OverridingChildData(Child.Get());
	if (TestTrue(TEXT("An overriding child has the HasStaticPermutationOverrides tag"), OverridingChildData.GetTagValue(TEXT("HasStaticPermutationOverrides"), Value)))
	{
		TestEqual(TEXT("A static override stashed is reported"), Value, FString(TEXT("True")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalMFIClearStashedOverridesTest,
	"Engine.Materials.Final.MFIClearStashedOverrides",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalMFIClearStashedOverridesTest::RunTest(const FString& Parameters)
{
	FGuid SwitchGuid;
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayerWithStaticSwitch(SwitchGuid);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> FinalInstance = CreateLayerInstance(Layer.Get(), TEXT("MLI_FinalClear_Final"), true);
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Child = CreateLayerInstance(FinalInstance.Get(), TEXT("MLI_FinalClear_Child"), false);
	FinalInstance->StaticSwitchParameterValues.Emplace(FMaterialParameterInfo(TEXT("UseRed")), false, true, SwitchGuid);
	Child->StaticSwitchParameterValues.Emplace(FMaterialParameterInfo(TEXT("UseRed")), true, true, SwitchGuid);
	Child->StaticComponentMaskParameterValues.Emplace(FMaterialParameterInfo(TEXT("Mask")), true, false, false, false, false, FGuid::NewGuid());
	FMaterialFunctionInstanceBuildData& FinalData = FinalInstance->GetPartial<FMaterialFunctionInstanceBuildData>();
	FMaterialFunctionInstanceBuildData& ChildData = Child->GetPartial<FMaterialFunctionInstanceBuildData>();
	FinalData.EnforceFinal();
	ChildData.EnforceFinal();

	if (!TestTrue(TEXT("The child starts with overrides stashed"), ChildData.HasStashedStaticPermutationOverrides()))
	{
		return false;
	}
	TestEqual(TEXT("The overridden switch entry is not stored"), Child->StaticSwitchParameterValues.Num(), 0);
	TestEqual(TEXT("An entry without bOverride is kept"), Child->StaticComponentMaskParameterValues.Num(), 1);

	TestFalse(TEXT("The final instance has nothing stashed to clear"), FinalData.ClearStashedStaticPermutationOverrides());
	TestEqual(TEXT("The final instance keeps its own override"), FinalInstance->StaticSwitchParameterValues.Num(), 1);

	TestTrue(TEXT("Clearing reports that it cleared something"), ChildData.ClearStashedStaticPermutationOverrides());
	TestFalse(TEXT("Nothing is stashed after clearing"), ChildData.HasStashedStaticPermutationOverrides());
	TestFalse(TEXT("A second clear has nothing to do"), ChildData.ClearStashedStaticPermutationOverrides());

	// Cleared overrides do not come back with the final ancestor gone
	FinalInstance->bFinal = false;
	TestFalse(TEXT("Nothing is put back after clearing"), ChildData.EnforceFinal());
	TestEqual(TEXT("The switch override is gone"), Child->StaticSwitchParameterValues.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalUsageFlagGoesToFinalAncestorTest,
	"Engine.Materials.Final.UsageFlagGoesToFinalAncestor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalUsageFlagGoesToFinalAncestorTest::RunTest(const FString& Parameters)
{
	if (!CanAutoSetUsageFlags())
	{
		AddWarning(TEXT("Usage flags are only auto set in an editor that is not playing, skipping."));
		return true;
	}

	const EMaterialUsage Usage = MATUSAGE_SkeletalMesh;
	const uint32 UsageBit = 1u << Usage;

	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	Material->MaterialDomain = MD_Surface;
	Material->bAutomaticallySetUsageInEditor = true;
	Material->SetUsageByFlag(Usage, false);
	TStrongObjectPtr<UMaterialInstanceConstant> FinalInstance = CreateInstance(Material.Get(), true);
	TStrongObjectPtr<UMaterialInstanceConstant> Child = CreateInstance(FinalInstance.Get(), false);
	FinalInstance->UpdateOverridableBaseProperties();
	Child->UpdateOverridableBaseProperties();
	Child->ValidateStaticPermutationAllowed();

	if (!TestFalse(TEXT("The child starts without the usage flag"), Child->GetUsageByFlag(Usage)))
	{
		return false;
	}
	TestTrue(TEXT("The child is disallowed from permuting before the call"), Child->bDisallowStaticParameterPermutations);

	FWarningCapture Capture;
	TestTrue(TEXT("SetMaterialUsage succeeds"), Child->SetMaterialUsage(Usage));

	TestTrue(TEXT("The final instance overrides the usage flag"), (FinalInstance->BasePropertyOverrides.bOverride_UsageFlags & UsageBit) != 0);
	TestTrue(TEXT("The final instance has the usage flag"), FinalInstance->GetUsageByFlag(Usage));
	TestFalse(TEXT("The child does not override the usage flag"), (Child->BasePropertyOverrides.bOverride_UsageFlags & UsageBit) != 0);
	TestTrue(TEXT("The child inherits the usage flag"), Child->GetUsageByFlag(Usage));

	Child->ValidateStaticPermutationAllowed();
	TestTrue(TEXT("The child is still disallowed from permuting"), Child->bDisallowStaticParameterPermutations);
	TestFalse(TEXT("No permutation warning"), Capture.AnyContainsBoth(FinalPermutationWarning, *Child->GetPathName()));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFinalUsageFlagWithoutFinalUnchangedTest,
	"Engine.Materials.Final.UsageFlagWithoutFinalUnchanged",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFinalUsageFlagWithoutFinalUnchangedTest::RunTest(const FString& Parameters)
{
	if (!CanAutoSetUsageFlags())
	{
		AddWarning(TEXT("Usage flags are only auto set in an editor that is not playing, skipping."));
		return true;
	}

	const EMaterialUsage Usage = MATUSAGE_SkeletalMesh;
	const uint32 UsageBit = 1u << Usage;

	TStrongObjectPtr<UMaterial> Material = CreateMaterial();
	Material->MaterialDomain = MD_Surface;
	Material->bAutomaticallySetUsageInEditor = true;
	Material->SetUsageByFlag(Usage, false);
	TStrongObjectPtr<UMaterialInstanceConstant> Instance = CreateInstance(Material.Get(), false);
	Instance->UpdateOverridableBaseProperties();

	if (!TestFalse(TEXT("The instance starts without the usage flag"), Instance->GetUsageByFlag(Usage)))
	{
		return false;
	}

	TestTrue(TEXT("SetMaterialUsage succeeds"), Instance->SetMaterialUsage(Usage));
	TestTrue(TEXT("The instance overrides the usage flag"), (Instance->BasePropertyOverrides.bOverride_UsageFlags & UsageBit) != 0);
	TestTrue(TEXT("The instance has the usage flag"), Instance->GetUsageByFlag(Usage));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
