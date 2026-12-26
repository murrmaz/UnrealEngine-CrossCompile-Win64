// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Engine/DepthFieldGlowInfo.h"
#include "Engine/MeshBuildSettings.h"
#include "Engine/StaticMaterial.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "Engine/StaticMeshDerivedDataEvents.h"
#include "Engine/StaticMeshDescriptionBulkData.h"
#include "Engine/StaticMeshSocket.h"
#include "Engine/Texture.h"
#include "ScriptPackageLowLevelTestTypes.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace UE::RenderAssets::Tests
{

// Without Engine, the tests module constructs /Script/Engine on its own and its types are found at their old paths
TEST_CASE("RenderAssets::ScriptPackage::TypesKeepEnginePath", "[RenderAssets][ScriptPackage]")
{
	UClass* Class = FindObject<UClass>(nullptr, TEXT("/Script/Engine.ScriptPackageLowLevelTestObject"));
	REQUIRE(Class == UScriptPackageLowLevelTestObject::StaticClass());
	CHECK(Class->GetPathName() == TEXT("/Script/Engine.ScriptPackageLowLevelTestObject"));
	CHECK(FindObject<UClass>(nullptr, TEXT("/Script/RenderAssetsTests.ScriptPackageLowLevelTestObject")) == nullptr);
	CHECK(FindObject<UClass>(nullptr, TEXT("/Script/RenderAssets.ScriptPackageLowLevelTestObject")) == nullptr);

	UPackage* Package = Class->GetOutermost();
	CHECK(Package->GetFName() == FName(TEXT("/Script/Engine")));
	CHECK(Package->HasAnyPackageFlags(PKG_CompiledIn));
	// A module that shares the package never gives it a kind; only Engine's own construction would, and Engine is runtime
	CHECK(!Package->HasAnyPackageFlags(PKG_EditorOnly | PKG_Developer | PKG_UncookedOnly));

	// The module's own types stay in its own package
	CHECK(UTexture::StaticClass()->GetOutermost()->GetFName() == FName(TEXT("/Script/RenderAssets")));

	// Saved static meshes, Blueprints and pins name the material slot struct by its Engine path
	CHECK(FStaticMaterial::StaticStruct()->GetPathName() == TEXT("/Script/Engine.StaticMaterial"));
	CHECK(FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.StaticMaterial")) == FStaticMaterial::StaticStruct());

	CHECK(FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.ScriptPackageLowLevelTestStruct")) == FScriptPackageLowLevelTestStruct::StaticStruct());
	CHECK(FindObject<UEnum>(nullptr, TEXT("/Script/Engine.EScriptPackageLowLevelTestEnum")) == StaticEnum<EScriptPackageLowLevelTestEnum>());
	UClass* InterfaceClass = FindObject<UClass>(nullptr, TEXT("/Script/Engine.ScriptPackageLowLevelTestInterface"));
	REQUIRE(InterfaceClass == UScriptPackageLowLevelTestInterface::StaticClass());
	CHECK(Class->ImplementsInterface(InterfaceClass));

	// Properties and functions are bound to the types at the old path
	const FStructProperty* StructProperty = CastField<FStructProperty>(Class->FindPropertyByName(TEXT("Struct")));
	REQUIRE(StructProperty);
	CHECK(StructProperty->Struct == FScriptPackageLowLevelTestStruct::StaticStruct());
	const FObjectPropertyBase* OtherProperty = CastField<FObjectPropertyBase>(Class->FindPropertyByName(TEXT("Other")));
	REQUIRE(OtherProperty);
	CHECK(OtherProperty->PropertyClass == Class);
	CHECK(Class->FindFunctionByName(TEXT("Twice")) != nullptr);

	UScriptPackageLowLevelTestObject* Default = Class->GetDefaultObject<UScriptPackageLowLevelTestObject>();
	REQUIRE(Default);
	CHECK(Default->GetPathName() == TEXT("/Script/Engine.Default__ScriptPackageLowLevelTestObject"));

	// Loading by path finds the type without an Engine module to load
	CHECK(LoadObject<UClass>(nullptr, TEXT("/Script/Engine.ScriptPackageLowLevelTestObject")) == Class);
	CHECK(StaticLoadClass(UObject::StaticClass(), nullptr, TEXT("/Script/Engine.ScriptPackageLowLevelTestObject")) == Class);

#if WITH_EDITORONLY_DATA
	// The GUID is UHT's hash, not a random one: Engine's (D zero) when Engine is in the target, otherwise the sharing
	// modules' combined hash (D one)
	CHECK(Package->GetPersistentGuid().C == 0u);
	CHECK(Package->GetPersistentGuid().D <= 1u);
#endif
}

// Canvas text items, Blueprints and saved font render info name the glow struct by its Engine path
TEST_CASE("RenderAssets::ScriptPackage::DepthFieldGlowInfo", "[RenderAssets][ScriptPackage]")
{
	UScriptStruct* Struct = FDepthFieldGlowInfo::StaticStruct();
	REQUIRE(Struct);
	CHECK(Struct->GetPathName() == TEXT("/Script/Engine.DepthFieldGlowInfo"));
	CHECK(FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.DepthFieldGlowInfo")) == Struct);
	CHECK(FindObject<UScriptStruct>(nullptr, TEXT("/Script/RenderAssets.DepthFieldGlowInfo")) == nullptr);
#if WITH_METADATA
	CHECK(Struct->HasMetaData(TEXT("BlueprintType")));
#endif

	for (const TCHAR* Name : { TEXT("bEnableGlow"), TEXT("GlowColor"), TEXT("GlowOuterRadius"), TEXT("GlowInnerRadius") })
	{
		const FProperty* Property = Struct->FindPropertyByName(Name);
		REQUIRE(Property);
		CHECK(Property->HasAnyPropertyFlags(CPF_BlueprintVisible));
	}

	// The struct's own equality: values only matter when the glow is on
	FDepthFieldGlowInfo A;
	FDepthFieldGlowInfo B;
	B.GlowColor = FLinearColor::Red;
	CHECK(A == B);
	A.bEnableGlow = true;
	CHECK(A != B);
	B.bEnableGlow = true;
	CHECK(A != B);
	B.GlowColor = A.GlowColor;
	CHECK(A == B);
	B.GlowInnerRadius = FVector2D(0.25, 0.5);
	CHECK(A != B);
}

// Saved static meshes, the components and Blueprints that refer to them, and cooked packages name the static mesh types by their Engine paths
TEST_CASE("RenderAssets::ScriptPackage::StaticMesh", "[RenderAssets][ScriptPackage]")
{
	const auto CheckEnginePath = [](const UField* Type, const TCHAR* Name)
	{
		REQUIRE(Type);
		INFO(Name);
		CHECK(Type->GetPathName() == FString::Printf(TEXT("/Script/Engine.%s"), Name));
		CHECK(Type->GetOutermost()->GetFName() == FName(TEXT("/Script/Engine")));
		CHECK(FindObject<UField>(nullptr, *FString::Printf(TEXT("/Script/Engine.%s"), Name)) == Type);
		CHECK(FindObject<UField>(nullptr, *FString::Printf(TEXT("/Script/RenderAssets.%s"), Name)) == nullptr);
	};

	CheckEnginePath(UStaticMesh::StaticClass(), TEXT("StaticMesh"));
	CheckEnginePath(UStaticMeshSocket::StaticClass(), TEXT("StaticMeshSocket"));
	CheckEnginePath(UStaticMeshDescriptionBulkData::StaticClass(), TEXT("StaticMeshDescriptionBulkData"));
#if WITH_EDITOR
	CheckEnginePath(UStaticMeshBuildEditorEvents::StaticClass(), TEXT("StaticMeshBuildEditorEvents"));
	CheckEnginePath(UStaticMeshDerivedDataEvents::StaticClass(), TEXT("StaticMeshDerivedDataEvents"));
#endif

	CheckEnginePath(FMeshSectionInfo::StaticStruct(), TEXT("MeshSectionInfo"));
	CheckEnginePath(FMeshSectionInfoMap::StaticStruct(), TEXT("MeshSectionInfoMap"));
	CheckEnginePath(FStaticMeshOptimizationSettings::StaticStruct(), TEXT("StaticMeshOptimizationSettings"));
	CheckEnginePath(FAssetEditorOrbitCameraPosition::StaticStruct(), TEXT("AssetEditorOrbitCameraPosition"));
	CheckEnginePath(FStaticMaterialMinimalInfo::StaticStruct(), TEXT("StaticMaterialMinimalInfo"));
	CheckEnginePath(FMaterialRemapIndex::StaticStruct(), TEXT("MaterialRemapIndex"));
	CheckEnginePath(FMeshBuildSettings::StaticStruct(), TEXT("MeshBuildSettings"));

	CheckEnginePath(StaticEnum<ENormalMode>(), TEXT("ENormalMode"));
	CheckEnginePath(StaticEnum<EImportanceLevel>(), TEXT("EImportanceLevel"));
	CheckEnginePath(StaticEnum<EOptimizationType>(), TEXT("EOptimizationType"));
	CheckEnginePath(StaticEnum<EStaticMeshPaintSupport>(), TEXT("EStaticMeshPaintSupport"));
	CheckEnginePath(StaticEnum<EStaticMeshLODStreaming>(), TEXT("EStaticMeshLODStreaming"));

	// Properties are bound to the types at the Engine path
	UClass* Class = UStaticMesh::StaticClass();
	const FArrayProperty* SocketsProperty = CastField<FArrayProperty>(Class->FindPropertyByName(TEXT("Sockets")));
	REQUIRE(SocketsProperty);
	const FObjectPropertyBase* SocketProperty = CastField<FObjectPropertyBase>(SocketsProperty->Inner);
	REQUIRE(SocketProperty);
	CHECK(SocketProperty->PropertyClass == UStaticMeshSocket::StaticClass());
	const FEnumProperty* PaintSupportProperty = CastField<FEnumProperty>(Class->FindPropertyByName(TEXT("StaticMeshPaintSupport")));
	REQUIRE(PaintSupportProperty);
	CHECK(PaintSupportProperty->GetEnum() == StaticEnum<EStaticMeshPaintSupport>());
	const FObjectPropertyBase* ReplacementMeshProperty = CastField<FObjectPropertyBase>(FMeshBuildSettings::StaticStruct()->FindPropertyByName(TEXT("DistanceFieldReplacementMesh")));
	REQUIRE(ReplacementMeshProperty);
	CHECK(ReplacementMeshProperty->PropertyClass == Class);
	CHECK(UStaticMeshDescriptionBulkData::StaticClass()->GetSuperClass()->GetPathName() == TEXT("/Script/MeshDescription.MeshDescriptionBaseBulkData"));
#if WITH_METADATA
	// Blueprints make and break the build settings
	CHECK(FMeshBuildSettings::StaticStruct()->HasMetaData(TEXT("BlueprintType")));
#endif
#if WITH_EDITORONLY_DATA
	const FStructProperty* SectionInfoMapProperty = CastField<FStructProperty>(Class->FindPropertyByName(UStaticMesh::GetSectionInfoMapName()));
	REQUIRE(SectionInfoMapProperty);
	CHECK(SectionInfoMapProperty->Struct == FMeshSectionInfoMap::StaticStruct());
#endif

	// Loading by path finds the class without an Engine module to load
	CHECK(LoadObject<UClass>(nullptr, TEXT("/Script/Engine.StaticMesh")) == Class);
	CHECK(StaticLoadClass(UObject::StaticClass(), nullptr, TEXT("/Script/Engine.StaticMeshSocket")) == UStaticMeshSocket::StaticClass());
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
