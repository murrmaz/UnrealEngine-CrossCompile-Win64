// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "HAL/PlatformProperties.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInstanceSupport.h"
#include "Misc/App.h"
#include "RenderingThread.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::RenderAssets::Tests
{

static const FScalarParameterValue* FindScalar(const UMaterialInstanceDynamic& Instance, FName Name)
{
	return Instance.ScalarParameterValues.FindByPredicate([Name](const FScalarParameterValue& Value) { return Value.ParameterInfo.Name == Name; });
}

struct FMaterialInstanceDynamicFixture
{
	FMaterialInstanceDynamicFixture()
		: Parent(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient))
		, Instance(UMaterialInstanceDynamic::Create(Parent.Get(), GetTransientPackage()))
	{
	}

	TStrongObjectPtr<UMaterial> Parent;
	TStrongObjectPtr<UMaterialInstanceDynamic> Instance;
};

TEST_CASE("RenderAssets::MaterialInstanceDynamic::ScalarParameters", "[RenderAssets][MaterialInstanceDynamic]")
{
	FMaterialInstanceDynamicFixture Fixture;
	UMaterialInstanceDynamic* Instance = Fixture.Instance.Get();
	REQUIRE(Instance);
	CHECK(Instance->Parent == Fixture.Parent.Get());

	Instance->SetScalarParameterValue(TEXT("Brightness"), 2.0f);
	const FScalarParameterValue* Brightness = FindScalar(*Instance, TEXT("Brightness"));
	REQUIRE(Brightness);
	CHECK(Brightness->ParameterValue == 2.0f);

	// Setting the same value again keeps a single override.
	Instance->SetScalarParameterValue(TEXT("Brightness"), 2.0f);
	CHECK(Instance->ScalarParameterValues.Num() == 1);

	int32 SpeedIndex = INDEX_NONE;
	CHECK(Instance->InitializeScalarParameterAndGetIndex(TEXT("Speed"), 1.0f, SpeedIndex));
	CHECK(SpeedIndex != INDEX_NONE);
	CHECK(Instance->SetScalarParameterByIndex(SpeedIndex, 3.0f));
	CHECK(FindScalar(*Instance, TEXT("Speed"))->ParameterValue == 3.0f);
	CHECK_FALSE(Instance->SetScalarParameterByIndex(1000, 3.0f));

	Instance->ClearParameterValues();
	CHECK(Instance->ScalarParameterValues.IsEmpty());
}

TEST_CASE("RenderAssets::MaterialInstanceDynamic::CopyUniformParameterIdentity", "[RenderAssets][MaterialInstance][MaterialInstanceDynamic]")
{
	FMaterialInstanceDynamicFixture Fixture;
	UMaterialInstanceDynamic* Source = Fixture.Instance.Get();
	TStrongObjectPtr<UMaterialInstanceDynamic> Target(UMaterialInstanceDynamic::Create(Fixture.Parent.Get(), GetTransientPackage()));
	REQUIRE(Source);
	REQUIRE(Target.Get());

	const FMaterialParameterInfo Global(TEXT("Weight"));
	const FMaterialParameterInfo LayerA(TEXT("Weight"), EMaterialParameterAssociation::LayerParameter, 1);
	const FMaterialParameterInfo LayerB(TEXT("Weight"), EMaterialParameterAssociation::LayerParameter, 2);
	const FMaterialParameterInfo Blend(TEXT("Weight"), EMaterialParameterAssociation::BlendParameter, 1);
	Source->SetScalarParameterValueByInfo(Global, 1.0f);
	Source->SetScalarParameterValueByInfo(LayerA, 2.0f);
	Source->SetScalarParameterValueByInfo(LayerB, 3.0f);
	Source->SetScalarParameterValueByInfo(Blend, 4.0f);
	REQUIRE(Source->ScalarParameterValues.Num() == 4);
	Target->SetScalarParameterValue(TEXT("Stale"), 5.0f);

	// No stack. Preserve the first key and last value in source order.
	auto CheckCopy = [&](float Expected)
	{
		Target->CopyMaterialUniformParameters(Source);
		if (FPlatformProperties::IsServerOnly())
		{
			CHECK(Target->ScalarParameterValues.IsEmpty());
			return;
		}
		REQUIRE(Target->ScalarParameterValues.Num() == 1);
		CHECK(Target->ScalarParameterValues[0].ParameterInfo == Global);
		CHECK(Target->ScalarParameterValues[0].ParameterValue == Expected);
	};
	CheckCopy(4.0f);
	Source->SetScalarParameterValueByInfo(Blend, 6.0f);
	CheckCopy(6.0f);

	// A new name keeps the source key, even when no stack can map its layer.
	const FMaterialParameterInfo Unique(TEXT("Unique"), EMaterialParameterAssociation::LayerParameter, 2);
	Source->SetScalarParameterValueByInfo(Unique, 7.0f);
	Target->CopyMaterialUniformParameters(Source);
	if (!FPlatformProperties::IsServerOnly())
	{
		REQUIRE(Target->ScalarParameterValues.Num() == 2);
		CHECK(Target->ScalarParameterValues[1].ParameterInfo == Unique);
		CHECK(Target->ScalarParameterValues[1].ParameterValue == 7.0f);
	}
}

// A small game sets a handful of scalars on one instance every frame.
TEST_CASE("RenderAssets::MaterialInstanceDynamic::PerFrameScalarUpdates", "[RenderAssets][MaterialInstanceDynamic]")
{
	FMaterialInstanceDynamicFixture Fixture;
	UMaterialInstanceDynamic* Instance = Fixture.Instance.Get();
	REQUIRE(Instance);

	const FName Names[] = { TEXT("Time"), TEXT("Row"), TEXT("Column"), TEXT("Fade"), TEXT("Flash"), TEXT("Level") };
	constexpr int32 NumFrames = 120;

	SECTION("By name")
	{
		for (int32 Frame = 0; Frame < NumFrames; ++Frame)
		{
			for (int32 Index = 0; Index < UE_ARRAY_COUNT(Names); ++Index)
			{
				Instance->SetScalarParameterValue(Names[Index], float(Frame * 10 + Index));
			}
		}
	}

	SECTION("By index")
	{
		int32 Indices[UE_ARRAY_COUNT(Names)];
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Names); ++Index)
		{
			REQUIRE(Instance->InitializeScalarParameterAndGetIndex(Names[Index], 0.0f, Indices[Index]));
		}
		for (int32 Frame = 0; Frame < NumFrames; ++Frame)
		{
			for (int32 Index = 0; Index < UE_ARRAY_COUNT(Names); ++Index)
			{
				REQUIRE(Instance->SetScalarParameterByIndex(Indices[Index], float(Frame * 10 + Index)));
			}
		}
	}

	CHECK(Instance->ScalarParameterValues.Num() == UE_ARRAY_COUNT(Names));
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Names); ++Index)
	{
		const FScalarParameterValue* Value = FindScalar(*Instance, Names[Index]);
		REQUIRE(Value);
		CHECK(Value->ParameterValue == float((NumFrames - 1) * 10 + Index));
	}

	// A process that can render gets every update on the render side: the parameters are not redundant with the parent, so the
	// instance has a proxy. A program without an RHI, such as this test, sends nothing to the render side.
	// The flush leaves the render thread idle, so the proxy can be read here.
	if (FApp::CanEverRender())
	{
		FlushRenderingCommands();
		const FMaterialInstanceRenderProxy* RenderProxy = Instance->GetInstanceRenderProxy();
		REQUIRE(RenderProxy);
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Names); ++Index)
		{
			FMaterialParameterValue Value;
			REQUIRE(RenderProxy->RenderThread_GetParameterValue<float>(FHashedMaterialParameterInfo(Names[Index]), Value));
			CHECK(Value.AsScalar() == float((NumFrames - 1) * 10 + Index));
		}
	}
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
