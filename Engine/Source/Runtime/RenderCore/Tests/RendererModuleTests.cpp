// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "RendererInterface.h"
#include "RendererModuleAccess.h"
#include "TestHarness.h"

namespace UE::RenderCore::RendererModuleTests
{
	// Opaque identities for pointer comparisons. Only the real renderer test binds a module reference.
	alignas(IRendererModule) uint8 CreatedModuleStorage;
	alignas(IRendererModule) uint8 SetModuleStorage;
	IRendererModule* const CreatedModule = reinterpret_cast<IRendererModule*>(&CreatedModuleStorage);
	IRendererModule* const SetModule = reinterpret_cast<IRendererModule*>(&SetModuleStorage);

	int32 CreateCount = 0;

	IRendererModule* CreateRendererModule()
	{
		++CreateCount;
		return CreatedModule;
	}
}

TEST_CASE("RenderCore::RendererModule::SetGetAndCreate", "[RenderCore][RendererModule]")
{
	using namespace UE::RenderCore::RendererModuleTests;
	using UE::RenderCore::Private::GetOrCreateRendererModule;
	CreateCount = 0;
	const FCreateRendererFunc PreviousCreateRendererFunc = SetCreateRendererFunc(&CreateRendererModule);
	IRendererModule* const PreviousRendererModule = SetRendererModule(nullptr);

	SECTION("Get creates the module when none is set")
	{
		CHECK(GetOrCreateRendererModule() == CreatedModule);
		CHECK(CreateCount == 1);
	}

	SECTION("Get returns the module that is set without creating one")
	{
		CHECK(SetRendererModule(SetModule) == nullptr);
		CHECK(GetOrCreateRendererModule() == SetModule);
		CHECK(CreateCount == 0);
	}

	SECTION("Get creates the module again once the set one is cleared")
	{
		SetRendererModule(SetModule);
		CHECK(SetRendererModule(nullptr) == SetModule);
		CHECK(GetOrCreateRendererModule() == CreatedModule);
		CHECK(CreateCount == 1);
	}

	SetRendererModule(PreviousRendererModule);
	CHECK(SetCreateRendererFunc(PreviousCreateRendererFunc) == &CreateRendererModule);
}

#endif // WITH_LOW_LEVEL_TESTS
