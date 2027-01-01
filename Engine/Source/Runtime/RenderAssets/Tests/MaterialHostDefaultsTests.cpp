// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The hosts a process gets when nothing above RenderAssets registers one: every answer is the safe "nothing here" one,
// most outputs are reset rather than left as they were, and registering no host keeps the default.
// Only RenderAssetsTests' own initialization leaves the defaults in place; a test target that starts Engine registers its hosts.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION

#include "Curves/CurveLinearColor.h"
#include "Engine/Font.h"
#include "Engine/Texture2D.h"
#include "MaterialCacheDefinitions.h"
#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialCompileHost.h"
#include "Materials/IMaterialEditorOnlyDataHost.h"
#include "Materials/IMaterialHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterfaceExtension.h"
#include "Materials/MaterialParameters.h"
#include "Materials/SharedSamplerStates.h"
#include "RHI.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

namespace UE::RenderAssets::Tests::MaterialHostDefaults
{

struct FObjects
{
	TStrongObjectPtr<UMaterial> Material{ NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient) };
	TStrongObjectPtr<UMaterialInstanceConstant> Instance{ NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient) };
	TStrongObjectPtr<UMaterialInstanceConstant> OtherInstance{ NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient) };
	TStrongObjectPtr<UMaterialFunction> Function{ NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient) };
	TStrongObjectPtr<UFont> Font{ NewObject<UFont>(GetTransientPackage(), NAME_None, RF_Transient) };
};

TEST_CASE("RenderAssets::MaterialHostDefaults::The hosts without Engine answer nothing", "[RenderAssets][MaterialHost]")
{
	FObjects Objects;
	REQUIRE(Objects.Material);
	REQUIRE(Objects.Instance);
	REQUIRE(Objects.OtherInstance);
	REQUIRE(Objects.Function);
	REQUIRE(Objects.Font);
	UMaterial& Material = *Objects.Material;
	UMaterialInstanceConstant& Instance = *Objects.Instance;

	SECTION("Material host")
	{
		UE::Materials::IMaterialHost& Host = UE::Materials::GetMaterialHost();

		// The material cache has no tags and every field entry comes back zeroed.
		const FGuid Tag = FGuid::NewGuid();
		CHECK(Host.GetMaterialCacheTagUniformData(Tag) == FUintVector4(ForceInitToZero));
		const UE::Materials::FMaterialCacheTagBindingView Binding = Host.GetMaterialCacheTagBindingData(Tag);
		CHECK(Binding.TagBufferSRV == nullptr);
		CHECK(Binding.PageTableSRV == nullptr);
		CHECK(Binding.PhysicalTextureSRVs.IsEmpty());
		FUintVector4 PackedEntry[8];
		for (FUintVector4& Entry : PackedEntry)
		{
			Entry = FUintVector4(7, 7, 7, 7);
		}
		Host.GetMaterialCacheFieldUniformData(nullptr, PackedEntry);
		for (const FUintVector4& Entry : PackedEntry)
		{
			CHECK(Entry == FUintVector4(ForceInitToZero));
		}
		const uint32 TagOffset = Host.AllocateMaterialCachePrimitiveTagOffset();
		CHECK(TagOffset == MATERIAL_CACHE_FIELD_INVALID_TAG);
		Host.FreeMaterialCachePrimitiveTagOffset(TagOffset);

		// Material cache callbacks are accepted and removed, and adding or removing them does not call them.
		bool bCalled = false;
		Host.AddMaterialCacheTagInvalidationCallback(Tag, [](void* Baton) { *static_cast<bool*>(Baton) = true; }, &bCalled);
		Host.AddMaterialCacheFieldInvalidationCallback([](void* Baton) { *static_cast<bool*>(Baton) = true; }, &bCalled);
		Host.RemoveMaterialCacheInvalidationCallbacks(&bCalled);
		CHECK_FALSE(bCalled);

		// The engine state of a process that has none.
		Host.OnAllMaterialRenderStateInvalidated();

		// Without Engine the extension partial keeps its defaults: no render trace outputs and no extension overrides.
		CHECK_FALSE(Material.GetPartial<FMaterialInterfaceExtension>().HasRenderTraceOutputs());
		CHECK(Instance.GetPartial<FMaterialInterfaceExtension>().AreNonRenderExtensionOverridesRedundant(Material));
		CHECK(Instance.GetPartial<FMaterialInterfaceExtension>().AreRenderRelevantExtensionOverridesRedundant(Material));
		FMaterialResource Resource;
		Resource.SetMaterial(&Material);
		CHECK_FALSE(Resource.HasRenderTracePhysicalMaterialOutputs());
		Instance.Parent = &Material;
		CHECK(Instance.AreNonParameterOverridesRedundant());

		// Without a streaming host the simple streamable asset manager is off.
		CHECK_FALSE(UStreamableRenderAsset::IsSimpleStreamableAssetManagerEnabled());

		// Without an RHI the shared sampler states are never created, and the outputs say so instead of keeping what they held.
		REQUIRE_FALSE(GIsRHIInitialized);
		int32 Placeholder = 0;
		FRHISamplerState* Wrap = reinterpret_cast<FRHISamplerState*>(&Placeholder);
		FRHISamplerState* Clamp = reinterpret_cast<FRHISamplerState*>(&Placeholder);
		GetWorldGroupSamplerStates(Wrap, Clamp);
		CHECK(Wrap == nullptr);
		CHECK(Clamp == nullptr);

		// Without Engine the extension has no overrides to compare, no toon profile type, and nothing to propagate.
		CHECK(Instance.GetPartial<FMaterialInterfaceExtension>().AreExtensionOverridesEquivalent(*Objects.OtherInstance));
		CHECK(Instance.GetPartial<FMaterialInterfaceExtension>().GetToonProfileType() == nullptr);
		Instance.GetPartial<FMaterialInterfaceExtension>().PropagateInstanceToonProfiles();

		// The optional renderer integrations report nothing registered.
		CHECK(Host.RemoveAllVirtualTextureProducerDestroyedCallbacks(&Placeholder) == 0);
		CHECK(Host.GetActiveMaterialUpdateTraceID() == 0);

		// Registering no host keeps the default one.
		UE::Materials::SetMaterialHost(nullptr);
		CHECK(&UE::Materials::GetMaterialHost() == &Host);
	}

	SECTION("Build host")
	{
		UE::Materials::IMaterialBuildHost& Host = UE::Materials::GetMaterialBuildHost();

		// A process without a build host never compiles on load and never fails on a shader error.
		CHECK_FALSE(Host.IsMaterialMapDDCEnabled());
		CHECK(Host.IsShaderCompilationSkipped());
		CHECK_FALSE(Host.AreShaderErrorsFatal());
		Host.FinishAllShaderCompilation();

		UE::Materials::SetMaterialBuildHost(nullptr);
		CHECK(&UE::Materials::GetMaterialBuildHost() == &Host);
	}

	SECTION("Extension build data")
	{
#if WITH_EDITORONLY_DATA
		// Without Engine the texture streaming data of a material counts as current and sorted, and setting it changes nothing.
		FMaterialInterfaceExtension& MaterialExtension = Material.GetPartial<FMaterialInterfaceExtension>();
		CHECK_FALSE(MaterialExtension.IsTextureStreamingDataOutdated(0));
		MaterialExtension.ResetTextureStreamingDataBuildState(0);
		CHECK(MaterialExtension.IsTextureStreamingDataSorted());

		// There is no import source or lighting guid, and a set lighting guid is not kept.
		FString Json(TEXT("Unchanged"));
		CHECK_FALSE(MaterialExtension.GetAssetImportDataJson(Json));
		CHECK(Json == TEXT("Unchanged"));
		MaterialExtension.SetBuildLightingGuid(FGuid::NewGuid());
		CHECK_FALSE(Material.GetLightingGuid().IsValid());

		CHECK_FALSE(MaterialExtension.UpdateLightmassTextureTracking());
		CHECK_FALSE(MaterialExtension.IsFrontMaterialConnected(true));
		CHECK_FALSE(Instance.GetPartial<FMaterialInterfaceExtension>().UpdateLightmassTextureTracking());

		// A material has no dependent functions to visit, and the walk counts as finished.
		int32 Visited = 0;
		CHECK(MaterialExtension.IterateDependentFunctions([&Visited](UMaterialFunctionInterface*) { ++Visited; return true; }));
		CHECK(Visited == 0);
#endif

#if WITH_EDITOR
		// Without Engine an instance has no parameters to update, no stash, no usage to set and adds nothing to the state CRC.
		FMaterialInterfaceExtension& InstanceExtension = Instance.GetPartial<FMaterialInterfaceExtension>();
		CHECK_FALSE(InstanceExtension.UpdateParameters());
		CHECK_FALSE(InstanceExtension.HasStashedStaticPermutationOverrides());
		CHECK_FALSE(InstanceExtension.EnforceFinal());
		CHECK_FALSE(InstanceExtension.SetMaterialUsageEditor(0));
		CHECK(InstanceExtension.AppendParameterStateIdCRC(1234u) == 1234u);
		TArray<FGuid> Guids;
		InstanceExtension.AppendReferencedTextureGuids(Guids);
		CHECK(Guids.IsEmpty());
#endif
	}

#if WITH_EDITOR
	SECTION("Compile host")
	{
		UE::Materials::IMaterialCompileHost& Host = UE::Materials::GetMaterialCompileHost();

		// Without MaterialBuild no external code is hashed into shader map ids.
		CHECK(Host.GetExternalCodeReferencesHash(FMaterialCachedExpressionData()) == 0);

		UE::Materials::SetMaterialCompileHost(nullptr);
		CHECK(&UE::Materials::GetMaterialCompileHost() == &Host);
	}
#endif

#if WITH_EDITORONLY_DATA
	SECTION("Editor-only data host")
	{
		UE::Materials::IMaterialEditorOnlyDataHost& Host = UE::Materials::GetMaterialEditorOnlyDataHost();

		// Without MaterialBuild there are no editor-only data classes or objects.
		CHECK(Host.GetEditorOnlyDataClass(static_cast<const UMaterialInterface&>(Material)) == nullptr);
		CHECK(Host.GetEditorOnlyDataClass(static_cast<const UMaterialFunctionInterface&>(*Objects.Function)) == nullptr);
		CHECK(Host.GetEditorOnlyDataObject(static_cast<const UMaterialInterface&>(Material)) == nullptr);
		CHECK(Host.GetEditorOnlyDataObject(static_cast<const UMaterialFunctionInterface&>(*Objects.Function)) == nullptr);
		CHECK(Host.GetMaterialInterfaceEditorOnlyData(Material) == nullptr);
		CHECK(Host.GetMaterialInstanceEditorOnlyData(Instance) == nullptr);
		CHECK(Host.GetMaterialEditorOnlyData(Material) == nullptr);
		CHECK(Host.GetMaterialFunctionInterfaceEditorOnlyData(*Objects.Function) == nullptr);
		CHECK(Host.GetMaterialFunctionEditorOnlyData(*Objects.Function) == nullptr);
		CHECK(Host.GetMaterialInstanceStaticParameters(Instance) == nullptr);
		TArray<UMaterialExpressionCustomOutput*> CustomOutputs;
		Host.GatherCustomOutputExpressions(Material, CustomOutputs);
		CHECK(CustomOutputs.IsEmpty());

		// The name editor-only data objects get comes from their owner's name.
		CHECK(UE::Materials::GetEditorOnlyDataName(TEXT("Material")) == TEXT("MaterialEditorOnlyData"));

		UE::Materials::SetMaterialEditorOnlyDataHost(nullptr);
		CHECK(&UE::Materials::GetMaterialEditorOnlyDataHost() == &Host);
	}
#endif
}

TEST_CASE("RenderAssets::MaterialHostDefaults::Font and curve atlas parameters need no host", "[RenderAssets][MaterialHost]")
{
	FObjects Objects;
	REQUIRE(Objects.Font);

	// A font parameter's texture is the font's page; a font without that page has none.
	CHECK(FMaterialParameterValue(Objects.Font.Get(), 0).AsTextureObject() == nullptr);
	CHECK(FMaterialParameterValue(static_cast<UFont*>(nullptr), 0).AsTextureObject() == nullptr);
	TStrongObjectPtr<UTexture2D> Page(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
	REQUIRE(Page);
	Objects.Font->Textures.Add(Page.Get());
	CHECK(FMaterialParameterValue(Objects.Font.Get(), 0).AsTextureObject() == Page.Get());
	CHECK(FMaterialParameterValue(Objects.Font.Get(), 1).AsTextureObject() == nullptr);
	CHECK(FMaterialParameterValue(Objects.Font.Get(), -1).AsTextureObject() == nullptr);

#if WITH_EDITORONLY_DATA
	// A scalar's curve and atlas keep their paths in the parameter metadata.
	const FSoftObjectPath CurvePath(TEXT("/Game/MaterialHostDefaults/Curve.Curve"));
	const FSoftObjectPath AtlasPath(TEXT("/Game/MaterialHostDefaults/Atlas.Atlas"));
	FScalarParameterValue Scalar;
	Scalar.AtlasData.bIsUsedAsAtlasPosition = true;
	Scalar.AtlasData.Curve = TSoftObjectPtr<UObject>(CurvePath);
	Scalar.AtlasData.Atlas = TSoftObjectPtr<UObject>(AtlasPath);
	FMaterialParameterMetadata Meta;
	Scalar.GetValue(Meta);
	CHECK(Meta.bUsedAsAtlasPosition);
	CHECK(Meta.ScalarCurve.ToSoftObjectPath().ToString() == CurvePath.ToString());
	CHECK(Meta.ScalarAtlas.ToSoftObjectPath().ToString() == AtlasPath.ToString());

	// A loaded curve is followed by reference, so the metadata has its current path after a rename.
	TStrongObjectPtr<UCurveLinearColor> Curve(NewObject<UCurveLinearColor>(GetTransientPackage(), TEXT("MaterialHostDefaultsCurve"), RF_Transient));
	REQUIRE(Curve);
	Scalar.AtlasData.Curve = TSoftObjectPtr<UObject>(Curve.Get());
	Curve->Rename(TEXT("MaterialHostDefaultsCurveRenamed"), nullptr, REN_DontCreateRedirectors | REN_NonTransactional);
	FMaterialParameterMetadata RenamedMeta;
	Scalar.GetValue(RenamedMeta);
	CHECK(RenamedMeta.ScalarCurve.Get() == Curve.Get());
	CHECK(RenamedMeta.ScalarCurve.ToSoftObjectPath().ToString() == FSoftObjectPath(Curve.Get()).ToString());
#endif
}

#if WITH_EDITOR
TEST_CASE("RenderAssets::MaterialHostDefaults::A dynamic instance takes the name of an existing one only inside a name reuse scope", "[RenderAssets][MaterialHost]")
{
	using UE::MaterialInstance::FDynamicNameReuseScope;

	FObjects Objects;
	REQUIRE(Objects.Material);
	REQUIRE(Objects.Function);
	UMaterial* Parent = Objects.Material.Get();
	UObject* Owner = Objects.Function.Get();
	UObject* Other = Objects.Font.Get();
	const FName Name(TEXT("MaterialHostDefaultsMID"));

	TStrongObjectPtr<UMaterialInstanceDynamic> First(UMaterialInstanceDynamic::Create(Parent, Owner, Name));
	REQUIRE(First);
	CHECK(First->GetFName() == Name);
	CHECK_FALSE(FDynamicNameReuseScope::IsOpenFor(*First));

	// Without a scope the new instance gets another name and the existing one stays.
	TStrongObjectPtr<UMaterialInstanceDynamic> Renamed(UMaterialInstanceDynamic::Create(Parent, Owner, Name));
	REQUIRE(Renamed);
	CHECK(Renamed->GetFName() != Name);
	CHECK(First->GetOuter() == Owner);

	// A scope for another object, even nested in one for the owner, leaves names alone unless the outer is inside the scoped one.
	{
		FDynamicNameReuseScope OtherScope(*Other);
		CHECK(FDynamicNameReuseScope::IsOpenFor(*Other));
		CHECK_FALSE(FDynamicNameReuseScope::IsOpenFor(*Owner));
		TStrongObjectPtr<UMaterialInstanceDynamic> Unscoped(UMaterialInstanceDynamic::Create(Parent, Owner, Name));
		REQUIRE(Unscoped);
		CHECK(Unscoped->GetFName() != Name);
		CHECK(First->GetOuter() == Owner);
	}

	// In a scope for the owner the new instance takes the name, and the existing one moves to the transient package.
	{
		FDynamicNameReuseScope OwnerScope(*Owner);
		FDynamicNameReuseScope OtherScope(*Other);
		CHECK(FDynamicNameReuseScope::IsOpenFor(*Owner));
		CHECK(FDynamicNameReuseScope::IsOpenFor(*First));
		TStrongObjectPtr<UMaterialInstanceDynamic> Reused(UMaterialInstanceDynamic::Create(Parent, Owner, Name));
		REQUIRE(Reused);
		CHECK(Reused->GetFName() == Name);
		CHECK(Reused->GetOuter() == Owner);
		CHECK(First->GetOuter() == GetTransientPackage());
	}

	CHECK_FALSE(FDynamicNameReuseScope::IsOpenFor(*Owner));
	CHECK_FALSE(FDynamicNameReuseScope::IsOpenFor(*Other));
}
#endif

} // namespace UE::RenderAssets::Tests::MaterialHostDefaults

#endif // WITH_LOW_LEVEL_TESTS
