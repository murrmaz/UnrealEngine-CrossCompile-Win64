// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/Array.h"
#include "Engine/SubsurfaceProfile.h"
#include "Materials/Material.h"
#include "Materials/MaterialEngineData.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInstanceEngineData.h"
#include "Materials/MaterialInterfaceExtension.h"
#include "PhysicalMaterials/PhysicalMaterial.h"
#include "Serialization/MemoryReader.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

namespace MaterialInterfaceExtensionTests
{
	template<typename ObjectType>
	static TStrongObjectPtr<ObjectType> NewTransient()
	{
		return TStrongObjectPtr<ObjectType>(NewObject<ObjectType>(GetTransientPackage(), NAME_None, RF_Transient));
	}

	/** Runs SerializeLegacyExtensionData of Material as a load of data saved before FortniteMainBranch version Version. */
	static void SerializeLegacyAsLoadBefore(UMaterialInterface& Material, FFortniteMainBranchObjectVersion::Type Version)
	{
		TArray<uint8> NoBytes;
		FMemoryReader Reader(NoBytes);
		Reader.SetCustomVersion(FFortniteMainBranchObjectVersion::GUID, int32(Version) - 1, TEXT("FortniteMainBranchObjectVersion"));
		Material.GetPartial<FMaterialInterfaceExtension>().SerializeLegacyExtensionData(Reader);
	}
}

// Only a material with render trace physical material outputs reports them; an instance never does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialInterfaceExtensionRenderTraceTest,
	"System.Engine.Materials.InterfaceExtension.RenderTraceOutputsFollowTheMaterial",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialInterfaceExtensionRenderTraceTest::RunTest(const FString& Parameters)
{
	using namespace MaterialInterfaceExtensionTests;

	TStrongObjectPtr<UMaterial> Material = NewTransient<UMaterial>();
	TStrongObjectPtr<UMaterialInstanceConstant> Instance = NewTransient<UMaterialInstanceConstant>();
	TStrongObjectPtr<UPhysicalMaterial> PhysicalMaterial = NewTransient<UPhysicalMaterial>();
	Instance->Parent = Material.Get();

	const FMaterialInterfaceExtension& MaterialExtension = Material->GetPartial<FMaterialInterfaceExtension>();
	const FMaterialInterfaceExtension& InstanceExtension = Instance->GetPartial<FMaterialInterfaceExtension>();

	TestFalse(TEXT("A material without outputs reports none"), MaterialExtension.HasRenderTraceOutputs());

	TArray<TObjectPtr<UPhysicalMaterial>> Outputs = { PhysicalMaterial.Get() };
	Material->GetPartial<FMaterialEngineData>().SetRenderTracePhysicalMaterialOutputs(Outputs);
	TestTrue(TEXT("A material with outputs reports them"), MaterialExtension.HasRenderTraceOutputs());
	TestFalse(TEXT("An instance of it reports none"), InstanceExtension.HasRenderTraceOutputs());
	return true;
}

// A physical material override makes an instance non-redundant without touching what the renderer sees; a subsurface profile override does both.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialInterfaceExtensionRedundancyTest,
	"System.Engine.Materials.InterfaceExtension.OverridesMakeAnInstanceNonRedundant",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialInterfaceExtensionRedundancyTest::RunTest(const FString& Parameters)
{
	using namespace MaterialInterfaceExtensionTests;

	TStrongObjectPtr<UMaterial> Material = NewTransient<UMaterial>();
	TStrongObjectPtr<UMaterialInstanceConstant> Instance = NewTransient<UMaterialInstanceConstant>();
	TStrongObjectPtr<UPhysicalMaterial> PhysicalMaterial = NewTransient<UPhysicalMaterial>();
	TStrongObjectPtr<USubsurfaceProfile> Profile = NewTransient<USubsurfaceProfile>();
	Instance->Parent = Material.Get();

	TestTrue(TEXT("An instance without overrides is redundant"), Instance->AreNonParameterOverridesRedundant());

	Instance->bOverridePhysMaterial = true;
	Instance->GetPartial<FMaterialInstanceEngineProperties>().PhysMaterial = PhysicalMaterial.Get();
	TestFalse(TEXT("A physical material override is not redundant"), Instance->AreNonParameterOverridesRedundant());
	TestTrue(TEXT("A physical material override is render redundant"), Instance->AreRenderRelevantNonParameterOverridesRedundant());

	Instance->bOverridePhysMaterial = false;
	Instance->GetPartial<FMaterialInstanceEngineProperties>().PhysMaterial = nullptr;
	Instance->bOverrideSubsurfaceProfile = true;
	Instance->SubsurfaceProfile = Profile.Get();
	TestFalse(TEXT("A subsurface profile override is not render redundant"), Instance->AreRenderRelevantNonParameterOverridesRedundant());
	TestFalse(TEXT("A subsurface profile override is not redundant"), Instance->AreNonParameterOverridesRedundant());

	// Classes derived from UMaterialInstance get the same extension.
	TStrongObjectPtr<UMaterialInstanceDynamic> Dynamic(UMaterialInstanceDynamic::Create(Material.Get(), GetTransientPackage()));
	TestTrue(TEXT("A dynamic instance without overrides is redundant"), Dynamic->AreNonParameterOverridesRedundant());
	Dynamic->bOverridePhysMaterial = true;
	Dynamic->GetPartial<FMaterialInstanceEngineProperties>().PhysMaterial = PhysicalMaterial.Get();
	TestFalse(TEXT("A dynamic instance's physical material override is not redundant"), Dynamic->AreNonParameterOverridesRedundant());
	return true;
}

// The physical material override flag is set only for data saved before the version that introduced it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialInterfaceExtensionLegacyDataTest,
	"System.Engine.Materials.InterfaceExtension.LegacyDataIsFixedUpOnLoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialInterfaceExtensionLegacyDataTest::RunTest(const FString& Parameters)
{
	using namespace MaterialInterfaceExtensionTests;

	TStrongObjectPtr<UMaterialInstanceConstant> Instance = NewTransient<UMaterialInstanceConstant>();
	TStrongObjectPtr<UPhysicalMaterial> PhysicalMaterial = NewTransient<UPhysicalMaterial>();

	Instance->bOverridePhysMaterial = false;
	Instance->GetPartial<FMaterialInstanceEngineProperties>().PhysMaterial = PhysicalMaterial.Get();
	SerializeLegacyAsLoadBefore(*Instance, FFortniteMainBranchObjectVersion::AddPhysMatOverrideFlag);
	TestTrue(TEXT("A legacy physical material sets the override flag"), bool(Instance->bOverridePhysMaterial));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
