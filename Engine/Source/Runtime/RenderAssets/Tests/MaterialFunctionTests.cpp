// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Material functions in a process without Engine: the default build host answers for the expression graph, which only
// Engine can read, so a function is an empty graph that still loads, saves its own properties and duplicates.

#if WITH_LOW_LEVEL_TESTS

#include "AssetRegistry/AssetData.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialFunctionMaterialLayer.h"
#include "Materials/MaterialFunctionMaterialLayerBlend.h"
#include "TestHarness.h"
#include "UObject/CoreRedirects.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

namespace UE::RenderAssets::Tests
{

TEST_CASE("RenderAssets::MaterialFunction::Classes moved from Engine are redirected", "[RenderAssets][MaterialFunction]")
{
	for (const TCHAR* Name : { TEXT("MaterialFunction"), TEXT("MaterialFunctionMaterialLayer"), TEXT("MaterialFunctionMaterialLayerBlend") })
	{
		const FCoreRedirectObjectName NewName = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Class, FCoreRedirectObjectName(FName(Name), NAME_None, TEXT("/Script/Engine")));
		CHECK(NewName.PackageName == FName(TEXT("/Script/RenderAssets")));
		CHECK(NewName.ObjectName == FName(Name));
	}
}

TEST_CASE("RenderAssets::MaterialFunction::A function without Engine", "[RenderAssets][MaterialFunction]")
{
	TStrongObjectPtr<UMaterialFunctionMaterialLayerBlend> Blend(NewObject<UMaterialFunctionMaterialLayerBlend>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer(NewObject<UMaterialFunctionMaterialLayer>(GetTransientPackage(), NAME_None, RF_Transient));
	REQUIRE(Blend);
	REQUIRE(Layer);

	UMaterialFunction* Function = Blend.Get();
	CHECK(Function->GetBaseFunction() == Function);
	CHECK(Function->GetBaseFunctionInterface() == Function);

	Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);
	CHECK(Function->GetMaterialFunctionUsage() == EMaterialFunctionUsage::MaterialLayerBlend);

	// The legacy fixup of layer blends reads the graph, so it does nothing here.
	Function->PostLoad();

#if WITH_EDITORONLY_DATA
	SECTION("Editor-only data and graph queries")
	{
		// The editor-only data classes live in MaterialBuild, so without it the default host names no class and nothing is created.
		const UMaterialFunctionInterface* AsInterface = Function;
		CHECK(AsInterface->GetEditorOnlyData() == nullptr);
		CHECK(Function->GetEditorOnlyData() == nullptr);
		Function->Modify();

		CHECK(Function->GetExpressions().IsEmpty());
		FMaterialFunctionInterfaceEditorFunctions& EditorFunctions = Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>();
		CHECK_FALSE(EditorFunctions.IsDependent(nullptr));
		CHECK(EditorFunctions.IsDependent(Function));
		CHECK_FALSE(EditorFunctions.IsDependent(Layer.Get()));

		CHECK(Function->LibraryCategoriesText.Num() == 1);
	}

	SECTION("A function instance depends on its parents")
	{
		TStrongObjectPtr<UMaterialFunctionInstance> Parent(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
		TStrongObjectPtr<UMaterialFunctionInstance> Child(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
		Parent->Parent = Function;
		Child->Parent = Parent.Get();

		TArray<UMaterialFunctionInterface*> Visited;
		FMaterialFunctionInterfaceEditorFunctions& ChildEditorFunctions = Child->GetPartial<FMaterialFunctionInterfaceEditorFunctions>();
		CHECK(ChildEditorFunctions.IterateDependentFunctions([&Visited](UMaterialFunctionInterface* Dependency) { Visited.Add(Dependency); return true; }));
		REQUIRE(Visited.Num() == 2);
		CHECK(Visited[0] == Function);
		CHECK(Visited[1] == Parent.Get());

		Visited.Reset();
		CHECK_FALSE(ChildEditorFunctions.IterateDependentFunctions([&Visited](UMaterialFunctionInterface* Dependency) { Visited.Add(Dependency); return false; }));
		CHECK(Visited.Num() == 1);

		// An instance answers for the function its parents lead to, so instances themselves do not count
		CHECK(ChildEditorFunctions.IsDependent(Function));
		CHECK_FALSE(ChildEditorFunctions.IsDependent(Parent.Get()));
		CHECK_FALSE(ChildEditorFunctions.IsDependent(Child.Get()));
		CHECK_FALSE(ChildEditorFunctions.IsDependent(Layer.Get()));
		Child->Parent = nullptr;
		CHECK_FALSE(ChildEditorFunctions.IsDependent(Child.Get()));
	}

	SECTION("The legacy description moves to the localized description on load")
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		Layer->Description = TEXT("Legacy description");
		Layer->PostLoad();
		CHECK(Layer->Description.IsEmpty());
		PRAGMA_ENABLE_DEPRECATION_WARNINGS

		const FAssetData AssetData(Layer.Get());
		FString Description;
		CHECK(AssetData.GetTagValue(TEXT("Description"), Description));
		CHECK(Description.Contains(TEXT("Legacy description")));
	}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	SECTION("Editor queries answer as an empty graph")
	{
		CHECK(Function->GetDescriptionText().IsEmpty());
		FMaterialFunctionInterfaceEditorFunctions& EditorFunctions = Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>();
		CHECK(EditorFunctions.IterateDependentFunctions([](UMaterialFunctionInterface*) { return false; }));
		CHECK_FALSE(EditorFunctions.HasFlippedCoordinates());
		CHECK(Function->GetPreviewMaterial() == nullptr);

		Function->CombinedInputTypes = 1;
		EditorFunctions.UpdateInputOutputTypes();
		CHECK(Function->CombinedInputTypes == 1);
	}
#endif // WITH_EDITOR

	SECTION("Duplicating to a saved package takes the function out of the library")
	{
		Layer->bExposeToLibrary = true;

		UMaterialFunctionMaterialLayer* EditingCopy = DuplicateObject(Layer.Get(), GetTransientPackage());
		REQUIRE(EditingCopy);
		CHECK(EditingCopy->bExposeToLibrary);

		UPackage* Package = CreatePackage(TEXT("/Temp/RenderAssetsTests/MaterialFunctionDuplicate"));
		UMaterialFunctionMaterialLayer* Copy = DuplicateObject(Layer.Get(), Package);
		REQUIRE(Copy);
		CHECK_FALSE(Copy->bExposeToLibrary);
		CHECK(Copy->StateId != Layer->StateId);

		Package->MarkAsGarbage();
	}
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
