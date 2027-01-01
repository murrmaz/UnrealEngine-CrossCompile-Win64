// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Materials/Material.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionMaterialLayer.h"
#include "Materials/MaterialFunctionMaterialLayerInstance.h"
#include "Materials/MaterialInstanceBuildData.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialLayersFunctions.h"
#include "Misc/TransactionObjectEvent.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace MaterialFunctionInstanceTests
{
	static TStrongObjectPtr<UMaterialFunctionMaterialLayer> CreateLayer()
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer(NewObject<UMaterialFunctionMaterialLayer>(GetTransientPackage(), NAME_None, RF_Transient));
		Layer->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);
		return Layer;
	}

	static TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> CreateInstance(UMaterialFunctionInterface* InParent)
	{
		TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Instance(NewObject<UMaterialFunctionMaterialLayerInstance>(GetTransientPackage(), NAME_None, RF_Transient));
		Instance->SetParent(InParent);
		return Instance;
	}

	/** Reports an edit of the property InName, as the details panel does. */
	static void NotifyEdited(UMaterialFunctionInstance& InOutInstance, FName InName)
	{
		FPropertyChangedEvent Event(FindFProperty<FProperty>(UMaterialFunctionInstance::StaticClass(), InName), EPropertyChangeType::ValueSet);
		InOutInstance.PostEditChangeProperty(Event);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFunctionInstanceFinalEditRecompilesTest,
	"Engine.Materials.FunctionInstance.FinalEditRecompiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFunctionInstanceFinalEditRecompilesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialFunctionInstanceTests;

	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayer();
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Instance = CreateInstance(Layer.Get());

	// The StateId is in the shader map id of every material that uses the instance
	const FGuid Initial = Instance->StateId;
	NotifyEdited(*Instance, GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, ScalarParameterValues));
	TestTrue(TEXT("Editing a scalar value alone does not recompile"), Instance->StateId == Initial);

	Instance->bFinal = true;
	NotifyEdited(*Instance, GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, bFinal));
	const FGuid AfterFinal = Instance->StateId;
	TestTrue(TEXT("Editing bFinal gives the instance a new StateId"), AfterFinal != Initial);

	NotifyEdited(*Instance, GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, Parent));
	const FGuid AfterParent = Instance->StateId;
	TestTrue(TEXT("Editing the parent gives the instance a new StateId"), AfterParent != AfterFinal);

	// Undo names the changed properties in the transaction event only
	auto NotifyUndone = [&Instance](FName InName)
	{
		FTransactionObjectChange Change;
		Change.DeltaChange.ChangedProperties.Add(InName);
		Instance->PostTransacted(FTransactionObjectEvent(FGuid::NewGuid(), FGuid::NewGuid(), ETransactionObjectEventType::UndoRedo, ETransactionObjectChangeCreatedBy::TransactionRecord, Change, nullptr));
	};
	NotifyUndone(GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, ScalarParameterValues));
	TestTrue(TEXT("Undoing an edit of a scalar value alone does not recompile"), Instance->StateId == AfterParent);
	NotifyUndone(GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, bFinal));
	TestTrue(TEXT("Undoing an edit of bFinal gives the instance a new StateId"), Instance->StateId != AfterParent);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFunctionInstancePreviewMaterialTest,
	"Engine.Materials.FunctionInstance.PreviewMaterial",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFunctionInstancePreviewMaterialTest::RunTest(const FString& Parameters)
{
	using namespace MaterialFunctionInstanceTests;

	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayer();
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Instance = CreateInstance(Layer.Get());
	Instance->ScalarParameterValues.Emplace(FMaterialParameterInfo(TEXT("Value")), 0.25f);
	Instance->StaticSwitchParameterValues.Emplace(FMaterialParameterInfo(TEXT("Switch")), true, true, FGuid::NewGuid());
	Instance->StaticComponentMaskParameterValues.Emplace(FMaterialParameterInfo(TEXT("Mask")), true, false, true, false, true, FGuid::NewGuid());

	UMaterialInstanceConstant* Preview = Cast<UMaterialInstanceConstant>(Instance->GetPreviewMaterial());
	if (!TestNotNull(TEXT("The instance has a preview material instance"), Preview))
	{
		return false;
	}
	TestTrue(TEXT("The preview derives from the preview material of the parent function"), Preview->Parent && Preview->Parent == Layer->GetPreviewMaterial());
	if (TestEqual(TEXT("The preview has the instance's value"), Preview->ScalarParameterValues.Num(), 1))
	{
		TestEqual(TEXT("Preview value"), Preview->ScalarParameterValues[0].ParameterValue, 0.25f);
	}
	const FStaticParameterSet StaticParameters = Preview->GetStaticParameters();
	TestTrue(TEXT("The preview has the instance's static switch"), StaticParameters.StaticSwitchParameters == Instance->StaticSwitchParameterValues);
	TestTrue(TEXT("The preview has the instance's component mask"), StaticParameters.EditorOnly.StaticComponentMaskParameters == Instance->StaticComponentMaskParameterValues);

	// The same material is kept, with the values the instance has now
	Instance->ScalarParameterValues[0].ParameterValue = 0.75f;
	TestTrue(TEXT("The preview material is reused"), Instance->GetPreviewMaterial() == Preview);
	if (TestEqual(TEXT("The reused preview has the instance's value"), Preview->ScalarParameterValues.Num(), 1))
	{
		TestEqual(TEXT("Updated preview value"), Preview->ScalarParameterValues[0].ParameterValue, 0.75f);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialFunctionInstanceLayerParameterInfoTest,
	"Engine.Materials.FunctionInstance.LayerParameterInfo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialFunctionInstanceLayerParameterInfoTest::RunTest(const FString& Parameters)
{
	using namespace MaterialFunctionInstanceTests;

	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = CreateLayer();
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Instance = CreateInstance(Layer.Get());
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Unused = CreateInstance(Layer.Get());

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UMaterialInstanceConstant> MaterialInstance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
	MaterialInstance->Parent = Material.Get();

	FMaterialLayersFunctions Layers;
	Layers.AddDefaultBackgroundLayer();
	Layers.AppendBlendedLayer();
	Layers.Layers[0] = Layer.Get();
	Layers.Layers[1] = Instance.Get();
	MaterialInstance->GetPartial<FMaterialInstanceBuildData>().SetMaterialLayers(Layers);

	// A Blueprint names a layer's parameter by the function in the layer, here an instance of the function in the layer below
	const FMaterialParameterInfo Info = MaterialInstance->GetParameterInfo(EMaterialParameterAssociation::LayerParameter, TEXT("Value"), Instance.Get());
	TestEqual(TEXT("The instance is found in its own layer"), Info.Index, 1);
	TestEqual(TEXT("The parameter keeps its name"), Info.Name, FName(TEXT("Value")));

	const FMaterialParameterInfo UnusedInfo = MaterialInstance->GetParameterInfo(EMaterialParameterAssociation::LayerParameter, TEXT("Value"), Unused.Get());
	TestTrue(TEXT("Another instance of the same function is not found"), UnusedInfo.Name.IsNone());
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
