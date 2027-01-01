// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Tests the parts of material function instances that a cooked game uses. This program has no editor code, so their editor functions
// are tested in MaterialBuild.

#if WITH_LOW_LEVEL_TESTS

#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionMaterialLayer.h"
#include "Materials/MaterialFunctionMaterialLayerBlendInstance.h"
#include "Materials/MaterialFunctionMaterialLayerInstance.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::RenderAssets::Tests
{

template<typename FunctionType>
static TStrongObjectPtr<FunctionType> NewTransientFunction()
{
	return TStrongObjectPtr<FunctionType>(NewObject<FunctionType>(GetTransientPackage(), NAME_None, RF_Transient));
}

TEST_CASE("RenderAssets::MaterialFunctionInstance::Classes keep their Engine paths", "[RenderAssets][MaterialFunction]")
{
	// Saved assets name these paths
	CHECK(UMaterialFunctionInstance::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialFunctionInstance"));
	CHECK(UMaterialFunctionMaterialLayerInstance::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialFunctionMaterialLayerInstance"));
	CHECK(UMaterialFunctionMaterialLayerBlendInstance::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialFunctionMaterialLayerBlendInstance"));
}

TEST_CASE("RenderAssets::MaterialFunctionInstance::Base function and usage", "[RenderAssets][MaterialFunction]")
{
	TStrongObjectPtr<UMaterialFunctionMaterialLayer> Layer = NewTransientFunction<UMaterialFunctionMaterialLayer>();
	Layer->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);

	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Middle = NewTransientFunction<UMaterialFunctionMaterialLayerInstance>();
	CHECK(Middle->GetBaseFunction() == nullptr);
	CHECK(Middle->GetMaterialFunctionUsage() == EMaterialFunctionUsage::Default);

	Middle->SetParent(Layer.Get());
	TStrongObjectPtr<UMaterialFunctionMaterialLayerInstance> Child = NewTransientFunction<UMaterialFunctionMaterialLayerInstance>();
	Child->SetParent(Middle.Get());
	CHECK(Child->Parent == Middle.Get());
	CHECK(Child->Base == Layer.Get());
	CHECK(Child->GetBaseFunction() == Layer.Get());
	CHECK(Child->GetBaseFunctionInterface() == Layer.Get());
	CHECK(Child->GetMaterialFunctionUsage() == EMaterialFunctionUsage::MaterialLayer);

	// A parent loop has no base function
	Middle->Parent = Child.Get();
	CHECK(Child->GetBaseFunction() == nullptr);
	CHECK(Child->GetMaterialFunctionUsage() == EMaterialFunctionUsage::Default);
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
