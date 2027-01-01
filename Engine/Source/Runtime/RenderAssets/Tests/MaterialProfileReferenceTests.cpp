// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The subsurface and specular profiles that materials and instances reference, without Engine: they reach the render proxy under the
// parameter names a material build uses, instances override them, and materials saved before the profile list existed fill it on load.

#if WITH_LOW_LEVEL_TESTS

#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "HAL/IConsoleManager.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInstanceSupport.h"
#include "Materials/MaterialProfileType.h"
#include "Materials/MaterialRenderProxy.h"
#include "RenderingThread.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "TestHarness.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

namespace UE::RenderAssets::Tests::MaterialProfileReferences
{

template<typename ObjectType>
static TStrongObjectPtr<ObjectType> NewTransient()
{
	return TStrongObjectPtr<ObjectType>(NewObject<ObjectType>(GetTransientPackage(), NAME_None, RF_Transient));
}

template<typename ProfileType>
static TStrongObjectPtr<ProfileType> NewProfile()
{
	TStrongObjectPtr<ProfileType> Profile = NewTransient<ProfileType>();
	Profile->Guid = FGuid::NewGuid();
	return Profile;
}

/** Turns Substrate on or off while in scope. Create materials outside it: some of their state is cached once per process. */
class FSubstrateScope
{
public:
	explicit FSubstrateScope(bool bEnable)
		: Variable(IConsoleManager::Get().FindConsoleVariable(TEXT("r.Substrate")))
	{
		REQUIRE(Variable);
		Variable->Set(bEnable ? 1 : 0, ECVF_SetByCode);
		CHECK(Variable->GetBool() == bEnable);
	}

	~FSubstrateScope()
	{
		Variable->Unset(ECVF_SetByCode);
	}

	UE_NONCOPYABLE(FSubstrateScope);

private:
	IConsoleVariable* Variable;
};

/** Reaches the protected proxy update that every change of an instance goes through. */
struct FProxyUpdate : public UMaterialInstance
{
	static void Run(UMaterialInstance& Instance)
	{
		(Instance.*(&FProxyUpdate::PropagateDataToMaterialProxy))();
		FlushRenderingCommands();
	}
};

/** No profile has this id: they go from -1 to 1. */
static constexpr float NoProfileId = 2.0f;

/** Makes a profile name that the proxy doesn't resolve give NoProfileId, instead of loading the default material, which these tests can't. */
static void SetNotFoundValue(UMaterialInstance& Instance, FName Name)
{
	FMaterialInstanceRenderProxy* Proxy = Instance.GetInstanceRenderProxy();
	REQUIRE(Proxy);
	ENQUEUE_RENDER_COMMAND(SetNotFoundValue)(
		[Proxy, Name](FRHICommandListImmediate&)
		{
			Proxy->RenderThread_UpdateParameter(FHashedMaterialParameterInfo(Name), NoProfileId);
		});
	FlushRenderingCommands();
}

/** The value a shader gets for a scalar parameter. */
static float GetScalar(const FMaterialRenderProxy& Proxy, const FMaterialParameterInfo& Parameter)
{
	const FMaterialResource Resource;
	FMaterialParameterValue Value;
	bool bFound = false;
	ENQUEUE_RENDER_COMMAND(GetScalar)(
		[&](FRHICommandListImmediate&)
		{
			const FMaterialRenderContext Context(&Proxy, Resource, /*bInShowSelection*/ false);
			bFound = Proxy.GetParameterValue(EMaterialParameterType::Scalar, FHashedMaterialParameterInfo(Parameter), Value, Context);
		});
	FlushRenderingCommands();
	REQUIRE(bFound);
	return Value.AsScalar();
}

TEST_CASE("RenderAssets::MaterialProfileReferences::RenderProxy", "[RenderAssets][Material][MaterialProfileReferences]")
{
	TStrongObjectPtr<USubsurfaceProfile> Subsurface = NewProfile<USubsurfaceProfile>();
	TStrongObjectPtr<USubsurfaceProfile> SubsurfaceOverride = NewProfile<USubsurfaceProfile>();
	TStrongObjectPtr<USpecularProfile> Specular = NewProfile<USpecularProfile>();
	TStrongObjectPtr<USpecularProfile> SpecularOverride = NewProfile<USpecularProfile>();

	TStrongObjectPtr<UMaterial> Material = NewTransient<UMaterial>();
	Material->SetShadingModel(MSM_SubsurfaceProfile);
	Material->SubsurfaceProfile = Subsurface.Get();
	Material->SubsurfaceProfiles.Add(Subsurface.Get());
	Material->SpecularProfiles.Add(Specular.Get());

	// Material <- Instance, and Material <- Parent <- Child.
	TStrongObjectPtr<UMaterialInstanceDynamic> Instance(UMaterialInstanceDynamic::Create(Material.Get(), GetTransientPackage()));
	TStrongObjectPtr<UMaterialInstanceConstant> Parent = NewTransient<UMaterialInstanceConstant>();
	Parent->Parent = Material.Get();
	TStrongObjectPtr<UMaterialInstanceDynamic> Child(UMaterialInstanceDynamic::Create(Parent.Get(), GetTransientPackage()));
	REQUIRE(Instance);
	REQUIRE(Child);

	// Dynamic instances share the proxy of their parent until they need one of their own.
	Instance->InitializeRenderProxy();
	Child->InitializeRenderProxy();
	REQUIRE(Instance->GetInstanceRenderProxy() != nullptr);
	REQUIRE(Child->GetInstanceRenderProxy() != nullptr);
	const FMaterialRenderProxy& InstanceProxy = *Instance->GetRenderProxy();
	const FMaterialRenderProxy& ChildProxy = *Child->GetRenderProxy();

	SECTION("Without Substrate the proxy holds the one subsurface profile that applies")
	{
		FSubstrateScope Substrate(false);
		FProxyUpdate::Run(*Instance);
		CHECK(InstanceProxy.GetSubsurfaceProfileRT().Profile == Subsurface.Get());
		CHECK(InstanceProxy.GetSubsurfaceProfileRT().GetProfileId() > 0.0f);
		CHECK(GetScalar(InstanceProxy, UE::Materials::GetSubsurfaceProfileParameterName()) == InstanceProxy.GetSubsurfaceProfileRT().GetProfileId());

		Instance->bOverrideSubsurfaceProfile = true;
		Instance->SubsurfaceProfile = SubsurfaceOverride.Get();
		FProxyUpdate::Run(*Instance);
		CHECK(InstanceProxy.GetSubsurfaceProfileRT().Profile == SubsurfaceOverride.Get());
		CHECK(GetScalar(InstanceProxy, UE::Materials::GetSubsurfaceProfileParameterName()) == InstanceProxy.GetSubsurfaceProfileRT().GetProfileId());
	}

	SECTION("With Substrate the proxy holds the material's profiles under the names a material build gives their parameters")
	{
		FSubstrateScope Substrate(true);
		FProxyUpdate::Run(*Instance);
		REQUIRE(InstanceProxy.NumSubsurfaceProfileRT() == 1);
		CHECK(InstanceProxy.GetSubsurfaceProfileRT(0).Profile == Subsurface.Get());
		CHECK(InstanceProxy.GetSubsurfaceProfileParameterNameRT(0) == SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Subsurface.Get()));
		CHECK(InstanceProxy.GetSubsurfaceProfileRT().Profile == nullptr);
		CHECK(GetScalar(InstanceProxy, UE::Materials::GetSubsurfaceProfileParameterName()) == InstanceProxy.GetSubsurfaceProfileRT(0).GetProfileId());
		REQUIRE(InstanceProxy.NumSpecularProfileRT() == 1);
		CHECK(InstanceProxy.GetSpecularProfileRT(0).Profile == Specular.Get());
		CHECK(InstanceProxy.GetSpecularProfileParameterNameRT(0) == SpecularProfile::CreateSpecularProfileParameterName(Specular.Get()));
		CHECK(InstanceProxy.GetSpecularProfileOverrideRT().Profile == nullptr);

		// A second update replaces the lists.
		FProxyUpdate::Run(*Instance);
		CHECK(InstanceProxy.NumSubsurfaceProfileRT() == 1);
		CHECK(InstanceProxy.NumSpecularProfileRT() == 1);
	}

	SECTION("With Substrate an instance keeps the parameters of its root material and adds the nearest override")
	{
		FSubstrateScope Substrate(true);
		FProxyUpdate::Run(*Child);
		CHECK(ChildProxy.GetSubsurfaceProfileRT().Profile == nullptr);
		CHECK(ChildProxy.GetSpecularProfileOverrideRT().Profile == nullptr);

		Parent->bOverrideSubsurfaceProfile = true;
		Parent->SubsurfaceProfile = SubsurfaceOverride.Get();
		Parent->bOverrideSpecularProfile = true;
		Parent->SpecularProfileOverride = SpecularOverride.Get();
		FProxyUpdate::Run(*Child);
		REQUIRE(ChildProxy.NumSubsurfaceProfileRT() == 1);
		CHECK(ChildProxy.GetSubsurfaceProfileRT(0).Profile == Subsurface.Get());
		CHECK(ChildProxy.GetSubsurfaceProfileRT().Profile == SubsurfaceOverride.Get());
		CHECK(ChildProxy.GetSubsurfaceProfileRT().GetProfileId() > 0.0f);
		REQUIRE(ChildProxy.NumSpecularProfileRT() == 1);
		CHECK(ChildProxy.GetSpecularProfileRT(0).Profile == Specular.Get());
		CHECK(ChildProxy.GetSpecularProfileOverrideRT().Profile == SpecularOverride.Get());
		CHECK(SpecularProfile::GetMaterialProfileType()->FindSlot(SpecularOverride.Get()) > 0);

		// Clearing the flags returns to the profiles of the material, even though the properties still hold the overrides.
		Parent->bOverrideSubsurfaceProfile = false;
		Parent->bOverrideSpecularProfile = false;
		FProxyUpdate::Run(*Child);
		CHECK(ChildProxy.GetSubsurfaceProfileRT().Profile == nullptr);
		CHECK(ChildProxy.GetSpecularProfileOverrideRT().Profile == nullptr);
	}

	SECTION("With Substrate a material without a profile list uses its single profile")
	{
		FSubstrateScope Substrate(true);
		Material->SubsurfaceProfiles.Empty();
		FProxyUpdate::Run(*Instance);
		REQUIRE(InstanceProxy.NumSubsurfaceProfileRT() == 1);
		CHECK(InstanceProxy.GetSubsurfaceProfileRT(0).Profile == Subsurface.Get());
	}

	SECTION("With Substrate a material with both kinds of profile gives the shader the id of each")
	{
		FSubstrateScope Substrate(true);
		const FName SubsurfaceName = SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Subsurface.Get());
		const FName SpecularName = SpecularProfile::CreateSpecularProfileParameterName(Specular.Get());
		SetNotFoundValue(*Instance, SubsurfaceName);
		SetNotFoundValue(*Instance, SpecularName);
		FProxyUpdate::Run(*Instance);
		REQUIRE(InstanceProxy.NumSubsurfaceProfileRT() == 1);
		REQUIRE(InstanceProxy.NumSpecularProfileRT() == 1);
		CHECK(GetScalar(InstanceProxy, SubsurfaceName) == InstanceProxy.GetSubsurfaceProfileRT(0).GetProfileId());
		CHECK(GetScalar(InstanceProxy, SpecularName) == InstanceProxy.GetSpecularProfileRT(0).GetProfileId());

		// A node in a material layer asks with a parameter of that layer.
		const EMaterialParameterAssociation Layer = EMaterialParameterAssociation::LayerParameter;
		const FName DefaultName = UE::Materials::GetSubsurfaceProfileParameterName();
		CHECK(GetScalar(InstanceProxy, FMaterialParameterInfo(DefaultName, Layer, 0)) == InstanceProxy.GetSubsurfaceProfileRT(0).GetProfileId());
		CHECK(GetScalar(InstanceProxy, FMaterialParameterInfo(SubsurfaceName, Layer, 0)) == InstanceProxy.GetSubsurfaceProfileRT(0).GetProfileId());
		CHECK(GetScalar(InstanceProxy, FMaterialParameterInfo(SpecularName, Layer, 0)) == InstanceProxy.GetSpecularProfileRT(0).GetProfileId());

		Instance->bOverrideSubsurfaceProfile = true;
		Instance->SubsurfaceProfile = SubsurfaceOverride.Get();
		Instance->bOverrideSpecularProfile = true;
		Instance->SpecularProfileOverride = SpecularOverride.Get();
		FProxyUpdate::Run(*Instance);
		CHECK(GetScalar(InstanceProxy, SubsurfaceName) == InstanceProxy.GetSubsurfaceProfileRT().GetProfileId());
		CHECK(GetScalar(InstanceProxy, SpecularName) == InstanceProxy.GetSpecularProfileOverrideRT().GetProfileId());
		CHECK(InstanceProxy.GetSubsurfaceProfileRT().GetProfileId() != InstanceProxy.GetSubsurfaceProfileRT(0).GetProfileId());
		CHECK(InstanceProxy.GetSpecularProfileOverrideRT().GetProfileId() != InstanceProxy.GetSpecularProfileRT(0).GetProfileId());
	}

	SECTION("With Substrate an instance overrides the single profile of a material without a profile list")
	{
		FSubstrateScope Substrate(true);
		Material->SubsurfaceProfiles.Empty();
		Instance->bOverrideSubsurfaceProfile = true;
		Instance->SubsurfaceProfile = SubsurfaceOverride.Get();

		// The shader asks for the profile of the material, because that is what its parameter is named after.
		const FName RootName = SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Subsurface.Get());
		SetNotFoundValue(*Instance, RootName);
		FProxyUpdate::Run(*Instance);
		REQUIRE(InstanceProxy.NumSubsurfaceProfileRT() == 1);
		CHECK(InstanceProxy.GetSubsurfaceProfileRT(0).Profile == Subsurface.Get());
		CHECK(InstanceProxy.GetSubsurfaceProfileParameterNameRT(0) == RootName);
		CHECK(GetScalar(InstanceProxy, RootName) == InstanceProxy.GetSubsurfaceProfileRT().GetProfileId());
	}

	SECTION("With Substrate an instance can bring the only subsurface profile")
	{
		FSubstrateScope Substrate(true);
		Material->SubsurfaceProfiles.Empty();
		Material->SubsurfaceProfile = nullptr;
		Instance->bOverrideSubsurfaceProfile = true;
		Instance->SubsurfaceProfile = SubsurfaceOverride.Get();
		FProxyUpdate::Run(*Instance);

		// The material has no profile to name a parameter after, and the parameter without a profile's name gives the override.
		CHECK(InstanceProxy.NumSubsurfaceProfileRT() == 0);
		REQUIRE(InstanceProxy.GetSubsurfaceProfileRT().Profile == SubsurfaceOverride.Get());
		CHECK(GetScalar(InstanceProxy, UE::Materials::GetSubsurfaceProfileParameterName()) == InstanceProxy.GetSubsurfaceProfileRT().GetProfileId());
	}
}

TEST_CASE("RenderAssets::MaterialProfileReferences::Redundancy", "[RenderAssets][Material][MaterialProfileReferences]")
{
	TStrongObjectPtr<USubsurfaceProfile> Subsurface = NewProfile<USubsurfaceProfile>();
	TStrongObjectPtr<USpecularProfile> Specular = NewProfile<USpecularProfile>();
	TStrongObjectPtr<USpecularProfile> SpecularOverride = NewProfile<USpecularProfile>();
	TStrongObjectPtr<UMaterial> Material = NewTransient<UMaterial>();
	Material->SpecularProfiles.Add(Specular.Get());
	TStrongObjectPtr<UMaterialInstanceDynamic> Instance(UMaterialInstanceDynamic::Create(Material.Get(), GetTransientPackage()));
	REQUIRE(Instance);
	CHECK(Instance->AreRenderRelevantNonParameterOverridesRedundant());

	SECTION("An instance with its own subsurface profile renders differently from its parent")
	{
		Instance->bOverrideSubsurfaceProfile = true;
		Instance->SubsurfaceProfile = Subsurface.Get();
		CHECK_FALSE(Instance->AreRenderRelevantNonParameterOverridesRedundant());
	}

	SECTION("With Substrate an override with the material's first subsurface profile still replaces the others")
	{
		TStrongObjectPtr<USubsurfaceProfile> Second = NewProfile<USubsurfaceProfile>();
		Material->SubsurfaceProfile = Subsurface.Get();
		Material->SubsurfaceProfiles.Add(Subsurface.Get());
		Material->SubsurfaceProfiles.Add(Second.Get());
		Instance->bOverrideSubsurfaceProfile = true;
		Instance->SubsurfaceProfile = Subsurface.Get();
		{
			FSubstrateScope Substrate(false);
			CHECK(Instance->AreRenderRelevantNonParameterOverridesRedundant());
		}
		{
			FSubstrateScope Substrate(true);
			CHECK_FALSE(Instance->AreRenderRelevantNonParameterOverridesRedundant());
		}
	}

	SECTION("An instance with its own specular profile does so only with Substrate, which is what renders it")
	{
		Instance->bOverrideSpecularProfile = true;
		Instance->SpecularProfileOverride = SpecularOverride.Get();
		{
			FSubstrateScope Substrate(false);
			CHECK(Instance->AreRenderRelevantNonParameterOverridesRedundant());
		}
		{
			FSubstrateScope Substrate(true);
			CHECK_FALSE(Instance->AreRenderRelevantNonParameterOverridesRedundant());
		}
	}
}

#if WITH_EDITORONLY_DATA // Without it, materials only load from cooked data.

TEST_CASE("RenderAssets::MaterialProfileReferences::LegacyLoad", "[RenderAssets][Material][MaterialProfileReferences]")
{
	TStrongObjectPtr<USubsurfaceProfile> Subsurface = NewProfile<USubsurfaceProfile>();
	TStrongObjectPtr<UMaterial> Source = NewTransient<UMaterial>();
	Source->SubsurfaceProfile = Subsurface.Get();

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes, /*bIsPersistent*/ true);
	FObjectAndNameAsStringProxyArchive WriterProxy(Writer, /*bInLoadIfFindFails*/ false);
	Source->Serialize(WriterProxy);

	auto LoadAsVersion = [&Bytes, &WriterProxy](UMaterial& Target, int32 FortniteMainVersion)
	{
		FMemoryReader Reader(Bytes, /*bIsPersistent*/ true);
		FObjectAndNameAsStringProxyArchive ReaderProxy(Reader, /*bInLoadIfFindFails*/ false);
		ReaderProxy.SetCustomVersions(WriterProxy.GetCustomVersions());
		ReaderProxy.SetCustomVersion(FFortniteMainBranchObjectVersion::GUID, FortniteMainVersion, TEXT("FortniteMainBranchObjectVersion"));
		Target.Serialize(ReaderProxy);
	};

	TStrongObjectPtr<UMaterial> Loaded = NewTransient<UMaterial>();

	SECTION("A current material loads the profile it was saved with and keeps an empty list")
	{
		LoadAsVersion(*Loaded, FFortniteMainBranchObjectVersion::LatestVersion);
		CHECK(Loaded->SubsurfaceProfile == Subsurface.Get());
		CHECK(Loaded->SubsurfaceProfiles.IsEmpty());
	}

	SECTION("A material from before the list gets its profile added, once")
	{
		LoadAsVersion(*Loaded, FFortniteMainBranchObjectVersion::SubsurfaceProfileGuid - 1);
		REQUIRE(Loaded->SubsurfaceProfiles.Num() == 1);
		CHECK(Loaded->SubsurfaceProfiles[0] == Subsurface.Get());

		LoadAsVersion(*Loaded, FFortniteMainBranchObjectVersion::SubsurfaceProfileGuid - 1);
		CHECK(Loaded->SubsurfaceProfiles.Num() == 1);
	}
}

TEST_CASE("RenderAssets::MaterialProfileReferences::InstanceSaveLoad", "[RenderAssets][Material][MaterialProfileReferences]")
{
	TStrongObjectPtr<USubsurfaceProfile> SubsurfaceOverride = NewProfile<USubsurfaceProfile>();
	TStrongObjectPtr<USpecularProfile> SpecularOverride = NewProfile<USpecularProfile>();
	TStrongObjectPtr<UMaterialInstanceConstant> Source = NewTransient<UMaterialInstanceConstant>();
	Source->bOverrideSubsurfaceProfile = true;
	Source->SubsurfaceProfile = SubsurfaceOverride.Get();
	Source->bOverrideSpecularProfile = true;
	Source->SpecularProfileOverride = SpecularOverride.Get();

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes, /*bIsPersistent*/ true);
	FObjectAndNameAsStringProxyArchive WriterProxy(Writer, /*bInLoadIfFindFails*/ false);
	Source->Serialize(WriterProxy);

	TStrongObjectPtr<UMaterialInstanceConstant> Loaded = NewTransient<UMaterialInstanceConstant>();
	REQUIRE(Loaded->SpecularProfileOverride == nullptr);
	FMemoryReader Reader(Bytes, /*bIsPersistent*/ true);
	FObjectAndNameAsStringProxyArchive ReaderProxy(Reader, /*bInLoadIfFindFails*/ false);
	ReaderProxy.SetCustomVersions(WriterProxy.GetCustomVersions());
	Loaded->Serialize(ReaderProxy);

	CHECK_FALSE(ReaderProxy.IsError());
	CHECK(Loaded->bOverrideSubsurfaceProfile);
	CHECK(Loaded->SubsurfaceProfile == SubsurfaceOverride.Get());
	CHECK(Loaded->bOverrideSpecularProfile);
	CHECK(Loaded->SpecularProfileOverride == SpecularOverride.Get());
}

#endif // WITH_EDITORONLY_DATA

} // namespace UE::RenderAssets::Tests::MaterialProfileReferences

#endif // WITH_LOW_LEVEL_TESTS
