// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Engine/ToonProfile.h"
#include "HAL/Event.h"
#include "HAL/IConsoleManager.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "Materials/MaterialProfileType.h"
#include "Materials/MaterialRenderProxy.h"
#include "Misc/App.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

namespace MaterialProxyProfileSyncTests
{
	/** Reaches the protected function that sends an instance's profiles to its render proxy. */
	struct FInstanceSync : public UMaterialInstance
	{
		static void Run(UMaterialInstance& Instance)
		{
			(Instance.*(&FInstanceSync::PropagateDataToMaterialProxy))();
		}
	};
}

// One update of an instance sends the specular profiles that the material holds and the toon profiles that Engine's data holds. The render
// thread gets the settings as they were at the update, not as they are when it runs.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialProxyProfileSyncTest,
	"System.Engine.Materials.ProxyProfileSync.InstanceSendsSpecularAndToonProfiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialProxyProfileSyncTest::RunTest(const FString& Parameters)
{
	using namespace MaterialProxyProfileSyncTests;

	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: this process cannot render, so material instances have no render proxies."));
		return true;
	}

	TStrongObjectPtr<USpecularProfile> Specular(NewObject<USpecularProfile>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<USpecularProfile> SpecularOverride(NewObject<USpecularProfile>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UToonProfile> Toon(NewObject<UToonProfile>(GetTransientPackage(), NAME_None, RF_Transient));
	Specular->Guid = FGuid::NewGuid();
	SpecularOverride->Guid = FGuid::NewGuid();
	Toon->Guid = FGuid::NewGuid();
	Specular->Settings.Format = ESpecularProfileFormat::HalfVector;
	SpecularOverride->Settings.Format = ESpecularProfileFormat::HalfVector;

	const FName ToonParameter(TEXT("TestToonProfile"));
	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	Material->SpecularProfiles.Add(Specular.Get());
	FDefaultToonProfileEntry& ToonEntry = Material->GetPartial<FMaterialInterfaceEngineData>().ToonProfiles.AddDefaulted_GetRef();
	ToonEntry.ToonProfile = Toon.Get();
	ToonEntry.ParameterName = ToonParameter;

	TStrongObjectPtr<UMaterialInstanceDynamic> Instance(UMaterialInstanceDynamic::Create(Material.Get(), GetTransientPackage()));
	Instance->bOverrideSpecularProfile = true;
	Instance->SpecularProfileOverride = SpecularOverride.Get();

	// A dynamic instance shares the proxy of its parent until it needs one of its own.
	Instance->InitializeRenderProxy();
	UTEST_TRUE(TEXT("The instance has a render proxy of its own"), Instance->GetInstanceRenderProxy() != nullptr);
	const FMaterialRenderProxy* Proxy = Instance->GetRenderProxy();

	// No frame renders inside this scope, so only the update below sees Substrate enabled.
	IConsoleVariable* Substrate = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Substrate"));
	UTEST_NOT_NULL(TEXT("r.Substrate exists"), Substrate);
	FlushRenderingCommands();
	Substrate->Set(1, ECVF_SetByCode);
	ON_SCOPE_EXIT
	{
		FlushRenderingCommands();
		Substrate->Unset(ECVF_SetByCode);
	};

	// Holds the render thread until the settings have changed. Without a render thread the commands run inside the update.
	FEventRef SettingsChanged(EEventMode::ManualReset);
	if (GIsThreadedRendering)
	{
		ENQUEUE_RENDER_COMMAND(WaitForChangedProfileSettings)(
			[&SettingsChanged](FRHICommandListImmediate&)
			{
				SettingsChanged->Wait();
			});
	}
	else
	{
		AddInfo(TEXT("No render thread: the settings are read during the update, so this run doesn't show that they are copied."));
	}
	FInstanceSync::Run(*Instance);
	Specular->Settings.Format = ESpecularProfileFormat::ViewLightVector;
	SpecularOverride->Settings.Format = ESpecularProfileFormat::ViewLightVector;
	SettingsChanged->Trigger();

	float SpecularId = 0.0f;
	float SpecularOverrideId = 0.0f;
	int32 SpecularSlot = INDEX_NONE;
	int32 SpecularOverrideSlot = INDEX_NONE;
	ENQUEUE_RENDER_COMMAND(ReadSpecularProfileIds)(
		[&, RootProfile = Specular.Get(), OverrideProfile = SpecularOverride.Get()](FRHICommandListImmediate&)
		{
			SpecularId = SpecularProfile::GetSpecularProfileId(RootProfile);
			SpecularOverrideId = SpecularProfile::GetSpecularProfileId(OverrideProfile);
			SpecularSlot = SpecularProfile::GetMaterialProfileType()->FindSlot(RootProfile);
			SpecularOverrideSlot = SpecularProfile::GetMaterialProfileType()->FindSlot(OverrideProfile);
		});
	FlushRenderingCommands();

	UTEST_EQUAL(TEXT("The proxy has the material's specular profile"), int32(Proxy->NumSpecularProfileRT()), 1);
	TestTrue(TEXT("It is the one the material holds"), Proxy->GetSpecularProfileRT(0).Profile == Specular.Get());
	TestTrue(TEXT("The proxy has the instance's specular override"), Proxy->GetSpecularProfileOverrideRT().Profile == SpecularOverride.Get());

	// The id of a half vector profile is negative, but so may be that of a profile without a slot.
	TestTrue(TEXT("The specular profile has a slot"), SpecularSlot > 0);
	TestTrue(TEXT("The specular override has a slot"), SpecularOverrideSlot > 0);
	TestTrue(TEXT("The specular profile has the settings from the update"), SpecularId < 0.0f);
	TestTrue(TEXT("The specular override has the settings from the update"), SpecularOverrideId < 0.0f);

	UTEST_EQUAL(TEXT("The proxy has the toon profile of Engine's data"), int32(Proxy->NumToonProfileRT()), 1);
	TestTrue(TEXT("It is the one the material's Engine data holds"), Proxy->GetToonProfileRT(0).Profile == Toon.Get());
	TestEqual(TEXT("It has the parameter name of the entry"), Proxy->GetToonProfileParameterNameRT(0), ToonParameter);
	return true;
}

// The shader of a Substrate material asks the material's own proxy for each profile by name. One that uses both kinds of profile gets both.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialProxyBothProfilesTest,
	"System.Engine.Materials.ProxyProfileSync.MaterialGivesSubsurfaceAndSpecularProfiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialProxyBothProfilesTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Skipped: compiling the shader map needs rendering."));
		return true;
	}
	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	TStrongObjectPtr<USubsurfaceProfile> Subsurface(NewObject<USubsurfaceProfile>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<USpecularProfile> Specular(NewObject<USpecularProfile>(GetTransientPackage(), NAME_None, RF_Transient));
	Subsurface->Guid = FGuid::NewGuid();
	Specular->Guid = FGuid::NewGuid();

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionSubstrateSlabBSDF* Slab = NewObject<UMaterialExpressionSubstrateSlabBSDF>(Material.Get());
	Slab->Material = Material.Get();
	Slab->SubsurfaceProfile = Subsurface.Get();
	Slab->SpecularProfile = Specular.Get();
	Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Slab);
	Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);
	Material->PreEditChange(nullptr);
	Material->PostEditChange();

	FMaterialResource* Resource = Material->GetMaterialResource(GShaderPlatformForFeatureLevel[GMaxRHIFeatureLevel]);
	UTEST_NOT_NULL(TEXT("The material has a resource for the running shader platform"), Resource);
	if (!Resource->IsGameThreadShaderMapComplete())
	{
		Resource->SubmitCompileJobs_GameThread(EShaderCompileJobPriority::High);
	}
	Resource->FinishCompilation();
	UTEST_TRUE(TEXT("The material compiled"), Resource->IsGameThreadShaderMapComplete());

	struct FResult
	{
		const UObject* SubsurfaceProfile = nullptr;
		const UObject* SpecularProfile = nullptr;
		bool bHasShaderMap = false;
		bool bFoundSubsurface = false;
		bool bFoundSpecular = false;
		int32 NumSubsurface = 0;
		int32 NumSpecular = 0;
		float SubsurfaceId = 0.0f;
		float SpecularId = 0.0f;
		float ExpectedSubsurfaceId = 0.0f;
		float ExpectedSpecularId = 0.0f;
	};
	FResult Result;
	ENQUEUE_RENDER_COMMAND(ReadProfileParameters)(
		[&Result, Proxy = Material->GetRenderProxy(),
			SubsurfaceName = SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Subsurface.Get()),
			SpecularName = SpecularProfile::CreateSpecularProfileParameterName(Specular.Get())](FRHICommandListImmediate&)
		{
			const FMaterial* RenderMaterial = Proxy->GetMaterialNoFallback(GMaxRHIFeatureLevel);
			Result.bHasShaderMap = RenderMaterial != nullptr;
			Result.NumSubsurface = Proxy->NumSubsurfaceProfileRT();
			Result.NumSpecular = Proxy->NumSpecularProfileRT();
			if (!Result.bHasShaderMap || Result.NumSubsurface != 1 || Result.NumSpecular != 1)
			{
				return;
			}

			const FMaterialRenderContext Context(Proxy, *RenderMaterial, false);
			FMaterialParameterValue Value;
			Result.bFoundSubsurface = Proxy->GetParameterValue(EMaterialParameterType::Scalar, FHashedMaterialParameterInfo(SubsurfaceName), Value, Context);
			Result.SubsurfaceId = Result.bFoundSubsurface ? Value.AsScalar() : 0.0f;
			Result.bFoundSpecular = Proxy->GetParameterValue(EMaterialParameterType::Scalar, FHashedMaterialParameterInfo(SpecularName), Value, Context);
			Result.SpecularId = Result.bFoundSpecular ? Value.AsScalar() : 0.0f;
			Result.SubsurfaceProfile = Proxy->GetSubsurfaceProfileRT(0).Profile;
			Result.SpecularProfile = Proxy->GetSpecularProfileRT(0).Profile;
			Result.ExpectedSubsurfaceId = Proxy->GetSubsurfaceProfileRT(0).GetProfileId();
			Result.ExpectedSpecularId = Proxy->GetSpecularProfileRT(0).GetProfileId();
		});
	FlushRenderingCommands();

	UTEST_TRUE(TEXT("The material compiled a shader map"), Result.bHasShaderMap);
	UTEST_EQUAL(TEXT("The proxy has the slab's subsurface profile"), Result.NumSubsurface, 1);
	UTEST_EQUAL(TEXT("The proxy has the slab's specular profile"), Result.NumSpecular, 1);
	TestTrue(TEXT("The subsurface profile is the slab's"), Result.SubsurfaceProfile == Subsurface.Get());
	TestTrue(TEXT("The specular profile is the slab's"), Result.SpecularProfile == Specular.Get());
	TestTrue(TEXT("The subsurface profile is found by its name"), Result.bFoundSubsurface);
	TestEqual(TEXT("Its name gives its id"), Result.SubsurfaceId, Result.ExpectedSubsurfaceId);
	TestTrue(TEXT("The specular profile is found by its name"), Result.bFoundSpecular);
	TestEqual(TEXT("Its name gives its id"), Result.SpecularId, Result.ExpectedSpecularId);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
