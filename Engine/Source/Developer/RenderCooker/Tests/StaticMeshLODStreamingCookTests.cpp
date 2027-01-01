// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Whether a static mesh cooks streamed LODs, without Engine. System.Engine.StaticMesh.EnableLODStreaming covers the editor.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR && !WITH_ENGINE

#include "Engine/StaticMesh.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Misc/ScopeExit.h"
#include "RenderCookerTestShaders.h"
#include "StaticMeshEditorData.h"
#include "TestHarness.h"
#include "UObject/Package.h"

#include <catch2/generators/catch_generators.hpp>

namespace UE::Cook::Tests
{

// Catches: a mesh build that reads another variable than the one the project's settings are applied to. The cooker then
// streams the LODs of a project that turned mesh streaming off, or inlines them for one that turned it on.
TEST_CASE("RenderCooker::StaticMeshLODStreaming::A mesh streams its LODs only when the project streams meshes", "[RenderCooker][StaticMesh]")
{
	const bool bEnabled = GENERATE(true, false);
	CAPTURE(bEnabled);

	IConsoleVariable* MeshStreaming = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MeshStreaming"));
	REQUIRE(MeshStreaming);
	MeshStreaming->Set(bEnabled ? 1 : 0, ECVF_SetByCode);
	ON_SCOPE_EXIT
	{
		MeshStreaming->Unset(ECVF_SetByCode);
	};
	REQUIRE(MeshStreaming->GetInt() == (bEnabled ? 1 : 0));

	// The project's setting must be the only thing that decides
	const ITargetPlatform* TargetPlatform = GetTestTargetPlatform();
	REQUIRE(TargetPlatform);
	REQUIRE(TargetPlatform->SupportsFeature(ETargetPlatformFeatures::MeshLODStreaming));
	REQUIRE_FALSE(TargetPlatform->HasEditorOnlyData());

	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	Mesh->NeverStream = false;
	Mesh->SetLODStreaming(EStaticMeshLODStreaming::Enabled);

	CHECK(Mesh->GetPartial<FStaticMeshEditorData>().GetEnableLODStreaming(TargetPlatform) == bEnabled);
}

} // namespace UE::Cook::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR && !WITH_ENGINE
