// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The material build's engine host: without one installed the build behaves as if no world renders materials and
// no editor is open; with one, updates and editor services reach it.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Engine/Texture2D.h"
#include "Engine/TextureCube.h"
#include "Engine/VolumeTexture.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionAntialiasedTextureMask.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTextureSampleParameterCube.h"
#include "Materials/MaterialExpressionTextureSampleParameterSubUV.h"
#include "Materials/MaterialExpressionTextureSampleParameterVolume.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialProperty.h"
#include "Materials/MaterialUpdateScope.h"
#include "MaterialBuildTestEngineHost.h"
#include "Misc/ScopeExit.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests
{

TEST_CASE("MaterialBuild::EngineHost::RoutesUpdatesAndServices", "[MaterialBuild][EngineHost]")
{
	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage());
	UMaterialInstanceConstant* Instance = NewObject<UMaterialInstanceConstant>(GetTransientPackage());
	TArray<UMaterialInterface*> Owners({ Material, Instance });

	// Without a host: no update context, no editor, nothing that can tell module packages apart.
	IMaterialBuildEngineHost& NoHost = GetEngineHost();
	CHECK_FALSE(NoHost.IsPlayingSessionInEditor());
	CHECK_FALSE(NoHost.CanGetReachableMaterialParameters());
	CHECK_FALSE(NoHost.IsUserModulePackage(Material->GetPackage()).IsSet());
	CHECK_FALSE(NoHost.HasMaterialOutputExpression(*Material, EMaterialOutputExpression::SingleLayerWater));
	CHECK_FALSE(NoHost.HasMaterialOutputExpression(*Material, EMaterialOutputExpression::ThinTranslucent));
	CHECK_FALSE(NoHost.HasMaterialOutputExpression(*Material, EMaterialOutputExpression::AbsorptionMedium));
	CHECK(NoHost.GetDefaultTexture() == nullptr);
	NoHost.OnMaterialAggregateCycleCleared(*NewObject<UMaterialAggregate>(GetTransientPackage()), TEXT("Attribute"));

	// Refraction is set by the material's own input only: an unplugged input, or the default constant of 1, sets none.
	UMaterialEditorOnlyData* EditorOnly = Material->GetEditorOnlyData();
	REQUIRE(EditorOnly);
	CHECK_FALSE(NoHost.IsRefractionPinPluggedIn(*Material));
	EditorOnly->Refraction.UseConstant = true;
	EditorOnly->Refraction.Constant = 1.0f;
	CHECK_FALSE(NoHost.IsRefractionPinPluggedIn(*Material));
	EditorOnly->Refraction.Constant = 1.33f;
	CHECK(NoHost.IsRefractionPinPluggedIn(*Material));
	EditorOnly->Refraction.UseConstant = false;
	{
		FMaterialUpdateScope Scope;
		CHECK(Scope.GetContext() == nullptr);
		Scope.AddMaterial(Material);
		Scope.AddMaterialInstance(Instance);
	}

	FRecordingHost Recording;
	SetEngineHost(&Recording);
	// A failed REQUIRE leaves the test early; the global must not keep pointing at Recording.
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };
	CHECK(&GetEngineHost() == &Recording);
	{
		FMaterialUpdateScope Scope(EMaterialUpdateOptions::SyncWithRenderingThread, SP_PCD3D_SM6);
		CHECK(Recording.NumBegun == 1);
		CHECK(Recording.LastOptions == EMaterialUpdateOptions::SyncWithRenderingThread);
		CHECK(Recording.LastPlatform == SP_PCD3D_SM6);
		REQUIRE(Scope.GetContext() == Recording.GetFakeContext());

		Scope.AddMaterial(Material);
		Scope.AddMaterialInstance(Instance);
		// A callee that is handed the scope's context adds to the same update.
		GetEngineHost().AddMaterialInstanceToUpdate(*Scope.GetContext(), *Instance);
		CHECK(Recording.NumEnded == 0);
	}
	CHECK(Recording.NumEnded == 1);
	CHECK(Recording.AddedMaterials == TArray<UMaterial*>({ Material }));
	CHECK(Recording.AddedInstances == TArray<UMaterialInstance*>({ Instance, Instance }));
	CHECK(Recording.AddedTo == TArray<FMaterialUpdateContext*>({ Recording.GetFakeContext(), Recording.GetFakeContext(), Recording.GetFakeContext() }));

	{
		FMaterialUpdateScope DefaultScope;
		CHECK(Recording.LastOptions == EMaterialUpdateOptions::Default);
	}
	CHECK(Recording.NumEnded == 2);

	CHECK(GetEngineHost().IsPlayingSessionInEditor());
	CHECK(GetEngineHost().IsUserModulePackage(Material->GetPackage()) == TOptional<bool>(false));
	CHECK(GetEngineHost().HasMaterialOutputExpression(*Material, EMaterialOutputExpression::ThinTranslucent));
	CHECK_FALSE(GetEngineHost().HasMaterialOutputExpression(*Material, EMaterialOutputExpression::AbsorptionMedium));
	GetEngineHost().OnMaterialUsageFlagsChanged(*Material, 0);
	CHECK(Recording.NumUsageChanges == 1);
	GetEngineHost().PublishToRenderState(Owners);
	CHECK(Recording.Published == Owners);
	GetEngineHost().RedrawViewports();
	CHECK(Recording.NumRedraws == 1);
	Recording.DefaultTexture = NewObject<UTexture2D>(GetTransientPackage());
	CHECK(GetEngineHost().GetDefaultTexture() == Recording.DefaultTexture);

	// An edit that makes an aggregate contain itself clears the reference and tells the host which attribute it was.
	UMaterialAggregate* Aggregate = NewObject<UMaterialAggregate>(GetTransientPackage());
	FMaterialAggregateAttribute& SelfReference = Aggregate->Attributes.AddDefaulted_GetRef();
	SelfReference.Name = TEXT("Self");
	SelfReference.Type = EMaterialAggregateAttributeType::Aggregate;
	SelfReference.Aggregate = Aggregate;
	FPropertyChangedEvent AggregateEdit(FMaterialAggregateAttribute::StaticStruct()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(FMaterialAggregateAttribute, Aggregate)), EPropertyChangeType::ValueSet);
	Aggregate->PostEditChangeProperty(AggregateEdit);
	CHECK(SelfReference.Aggregate == nullptr);
	CHECK(Recording.ClearedAggregateAttributes == TArray<FName>({ TEXT("Self") }));

	// Uninstalling puts back the host that does nothing; an update already started still ends where it began.
	{
		FMaterialUpdateScope OpenScope;
		SetEngineHost(nullptr);
		CHECK(&GetEngineHost() == &NoHost);
	}
	CHECK(Recording.NumBegun == 3);
	CHECK(Recording.NumEnded == 3);
	{
		FMaterialUpdateScope Scope;
		CHECK(Scope.GetContext() == nullptr);
	}
	CHECK(Recording.NumBegun == 3);
}

// The function call, input and output expressions live in MaterialBuild but keep their Engine paths, which saved
// assets use. Without Engine, a material still finds the input of each property, function input names stay unique,
// and the editor hooks reach the host.
TEST_CASE("MaterialBuild::FunctionExpressions::PathsInputsAndHost", "[MaterialBuild][FunctionExpressions]")
{
	CHECK(UMaterialExpressionMaterialFunctionCall::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionMaterialFunctionCall"));
	CHECK(UMaterialExpressionFunctionInput::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionFunctionInput"));
	CHECK(UMaterialExpressionFunctionOutput::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionFunctionOutput"));
	CHECK(FFunctionExpressionInput::StaticStruct()->GetPathName() == TEXT("/Script/Engine.FunctionExpressionInput"));
	CHECK(FFunctionExpressionOutput::StaticStruct()->GetPathName() == TEXT("/Script/Engine.FunctionExpressionOutput"));
	CHECK(StaticEnum<EFunctionInputType>()->GetPathName() == TEXT("/Script/Engine.EFunctionInputType"));
	CHECK(StaticEnum<EBlendInputRelevance>()->GetPathName() == TEXT("/Script/Engine.EBlendInputRelevance"));

	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage());
	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	REQUIRE(EditorOnlyData);
	CHECK(EditorOnlyData->GetExpressionInputForProperty(MP_BaseColor) == &EditorOnlyData->BaseColor);
	CHECK(EditorOnlyData->GetExpressionInputForProperty(MP_CustomData0) == &EditorOnlyData->ClearCoat);
	CHECK(EditorOnlyData->GetExpressionInputForProperty(MP_CustomizedUVs2) == &EditorOnlyData->CustomizedUVs[2]);
	CHECK(EditorOnlyData->GetExpressionInputForProperty(MP_MAX) == nullptr);

	UMaterialExpressionFunctionInput* FirstInput = NewObject<UMaterialExpressionFunctionInput>(Material);
	UMaterialExpressionFunctionInput* SameNameInput = NewObject<UMaterialExpressionFunctionInput>(Material);
	for (UMaterialExpressionFunctionInput* Input : { FirstInput, SameNameInput })
	{
		Input->Material = Material;
		EditorOnlyData->ExpressionCollection.AddExpression(Input);
	}
	SameNameInput->ValidateName();
	CHECK(SameNameInput->InputName == FName(TEXT("In"), 2));

	FRecordingHost Recording;
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	// Changing the called function changes the node's pins, so the node the editor shows is recreated.
	UMaterialExpressionMaterialFunctionCall* Call = NewObject<UMaterialExpressionMaterialFunctionCall>(Material);
	Call->Material = Material;
	CHECK_FALSE(Call->SetMaterialFunction(nullptr));
	CHECK(Recording.NumRecreatedNodes == 1);
	CHECK(Recording.NumPropertyWindowRebuilds == 0);

	// An edit to a function input can change which of its properties are shown, so the property windows are rebuilt.
	FPropertyChangedEvent DescriptionEdit(UMaterialExpressionFunctionInput::StaticClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialExpressionFunctionInput, Description)), EPropertyChangeType::ValueSet);
	FirstInput->PostEditChangeProperty(DescriptionEdit);
	CHECK(Recording.NumPropertyWindowRebuilds == 1);
	CHECK(Recording.NumRecreatedNodes == 1);
}

TEST_CASE("MaterialBuild::EngineHost::TextureExpressionsStartWithTheHostTexture", "[MaterialBuild][EngineHost]")
{
	// Without a host, nothing loads the engine's textures and texture expressions start without one.
	CHECK(NewObject<UMaterialExpressionTextureSampleParameter2D>(GetTransientPackage())->Texture == nullptr);
	CHECK(GetEngineHost().GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::Texture2D) == nullptr);
	CHECK(GetEngineHost().GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::TextureCube) == nullptr);
	CHECK(GetEngineHost().GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::VolumeTexture) == nullptr);
	CHECK(NewObject<UMaterialExpressionTextureSampleParameterVolume>(GetTransientPackage())->Texture == nullptr);

	FRecordingHost Recording;
	Recording.ExpressionDefaultTexture2D = NewObject<UTexture2D>(GetTransientPackage());
	Recording.ExpressionDefaultTextureCube = NewObject<UTextureCube>(GetTransientPackage());
	Recording.ExpressionDefaultVolumeTexture = NewObject<UVolumeTexture>(GetTransientPackage());
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	using EKind = EMaterialExpressionDefaultTexture;
	auto CheckStartTexture = [&Recording](UClass* Class, EKind ExpectedKind)
	{
		INFO(Class->GetName());
		Recording.ExpressionDefaultTextureKinds.Reset();
		UMaterialExpressionTextureBase* Expression = NewObject<UMaterialExpressionTextureBase>(GetTransientPackage(), Class);
		UTexture* Expected = ExpectedKind == EKind::VolumeTexture ? Recording.ExpressionDefaultVolumeTexture :
			ExpectedKind == EKind::TextureCube ? Recording.ExpressionDefaultTextureCube : Recording.ExpressionDefaultTexture2D;
		CHECK(Expression->Texture == Expected);
		CHECK(Recording.ExpressionDefaultTextureKinds.Contains(ExpectedKind));
	};
	CheckStartTexture(UMaterialExpressionTextureSampleParameter2D::StaticClass(), EKind::Texture2D);
	CheckStartTexture(UMaterialExpressionTextureSampleParameterSubUV::StaticClass(), EKind::Texture2D);
	CheckStartTexture(UMaterialExpressionAntialiasedTextureMask::StaticClass(), EKind::Texture2D);
	CheckStartTexture(UMaterialExpressionTextureObject::StaticClass(), EKind::Texture2D);
	CheckStartTexture(UMaterialExpressionTextureObjectParameter::StaticClass(), EKind::Texture2D);
	CheckStartTexture(UMaterialExpressionTextureSampleParameterCube::StaticClass(), EKind::TextureCube);
	CheckStartTexture(UMaterialExpressionTextureSampleParameterVolume::StaticClass(), EKind::VolumeTexture);
}

} // namespace UE::MaterialBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
