// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/StaticMesh.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineRenderResources.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshRenderData.h"
#include "StaticMeshVertexFactories.h"
#include "UObject/Package.h"

/**
 * FStaticMeshEditorData::GetEnableLODStreaming for a cook platform: never with NeverStream, r.MeshStreaming 0 or a platform with editor-only data;
 * otherwise the mesh's LODStreaming setting, and for Default its LOD group's setting on that platform.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshEnableLODStreamingTest, "System.Engine.StaticMesh.EnableLODStreaming",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshEnableLODStreamingTest::RunTest(const FString& Parameters)
{
	ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
	const ITargetPlatform* StreamingPlatform = nullptr;
	for (const ITargetPlatform* Platform : TargetPlatformManager.GetTargetPlatforms())
	{
		if (Platform->SupportsFeature(ETargetPlatformFeatures::MeshLODStreaming) && !Platform->HasEditorOnlyData())
		{
			StreamingPlatform = Platform;
			break;
		}
	}
	UTEST_NOT_NULL(TEXT("A cook platform supports mesh LOD streaming"), StreamingPlatform);
	const ITargetPlatform* EditorPlatform = TargetPlatformManager.GetRunningTargetPlatform();
	UTEST_TRUE(TEXT("The running platform has editor-only data"), EditorPlatform && EditorPlatform->HasEditorOnlyData());

	IConsoleVariable* MeshStreaming = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MeshStreaming"));
	UTEST_NOT_NULL(TEXT("r.MeshStreaming exists"), MeshStreaming);
	// Writes below the variable's current priority are ignored, so they use at least that priority, under a tag of their own. On exit,
	// unsetting that tag removes the entry they added to the priority history (an existing entry of a single-value priority keeps its
	// own tag and only took their value), and what is still different is set back: the value, then the priority.
	const int32 SavedMeshStreaming = MeshStreaming->GetInt();
	const EConsoleVariableFlags SavedSetBy = EConsoleVariableFlags(MeshStreaming->GetFlags() & ECVF_SetByMask);
	const EConsoleVariableFlags SetBy = EConsoleVariableFlags(FMath::Max<uint32>(SavedSetBy, ECVF_SetByCode));
	const IConsoleVariable::FSetContext TestContext(SetBy, TEXT("StaticMeshLODStreamingTest"));
	{
		ON_SCOPE_EXIT
		{
			MeshStreaming->Unset(SetBy, TestContext.Tag);
			if (MeshStreaming->GetInt() != SavedMeshStreaming)
			{
				MeshStreaming->Set(SavedMeshStreaming, EConsoleVariableFlags(MeshStreaming->GetFlags() & ECVF_SetByMask));
			}
			MeshStreaming->SetFlags(EConsoleVariableFlags((MeshStreaming->GetFlags() & ~ECVF_SetByMask) | SavedSetBy));
		};
		MeshStreaming->Set(1, TestContext);
		UTEST_EQUAL(TEXT("r.MeshStreaming is set to 1"), MeshStreaming->GetInt(), 1);

		UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		const FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
		Mesh->NeverStream = false;

		Mesh->SetLODStreaming(EStaticMeshLODStreaming::Enabled);
		UTEST_TRUE(TEXT("Enabled streams on the cook platform"), EditorData.GetEnableLODStreaming(StreamingPlatform));
		UTEST_FALSE(TEXT("Nothing streams on a platform with editor-only data"), EditorData.GetEnableLODStreaming(EditorPlatform));

		Mesh->NeverStream = true;
		UTEST_FALSE(TEXT("NeverStream turns streaming off"), EditorData.GetEnableLODStreaming(StreamingPlatform));
		Mesh->NeverStream = false;

		MeshStreaming->Set(0, TestContext);
		UTEST_EQUAL(TEXT("r.MeshStreaming is set to 0"), MeshStreaming->GetInt(), 0);
		UTEST_FALSE(TEXT("r.MeshStreaming 0 turns streaming off"), EditorData.GetEnableLODStreaming(StreamingPlatform));
		MeshStreaming->Set(1, TestContext);

		Mesh->SetLODStreaming(EStaticMeshLODStreaming::Disabled);
		UTEST_FALSE(TEXT("Disabled doesn't stream"), EditorData.GetEnableLODStreaming(StreamingPlatform));

		Mesh->SetLODStreaming(EStaticMeshLODStreaming::Default);
		const bool bGroupStreams = StreamingPlatform->GetStaticMeshLODSettings().GetLODGroup(Mesh->GetLODGroup()).IsLODStreamingSupported();
		UTEST_EQUAL(TEXT("Default follows the LOD group on the cook platform"), EditorData.GetEnableLODStreaming(StreamingPlatform), bGroupStreams);
	}
	UTEST_EQUAL(TEXT("r.MeshStreaming gets its value back"), MeshStreaming->GetInt(), SavedMeshStreaming);
	UTEST_EQUAL(TEXT("r.MeshStreaming gets its priority back"), uint32(MeshStreaming->GetFlags() & ECVF_SetByMask), uint32(SavedSetBy));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshProxyVertexFactoriesTest, "System.Engine.StaticMesh.ProxyVertexFactories",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshProxyVertexFactoriesTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	IStaticMeshRenderResources* Resources = Cast<IStaticMeshRenderResources>(Mesh);
	UTEST_NOT_NULL(TEXT("The mesh has render resources"), Resources);

	FStaticMeshRenderData RenderData;
	RenderData.RayTracingProxy = new FStaticMeshRayTracingProxy;
	FStaticMeshRayTracingProxy& Proxy = *RenderData.RayTracingProxy;
	ON_SCOPE_EXIT { Resources->FreeVertexFactories(RenderData); };

	// A stripped LOD has no vertices, so it requires no RHI initialization.
	FStaticMeshRayTracingProxyLOD* LOD = new FStaticMeshRayTracingProxyLOD;
	LOD->VertexBuffers = new FStaticMeshVertexBuffers;
	Proxy.LODs.Add(LOD);
	Proxy.bUsingRenderingLODs = true;
	FStaticMeshRenderResources::InitVertexFactories(Proxy, Mesh);
	UTEST_NULL(TEXT("Shared LODs use the mesh's vertex factories"), Proxy.LODVertexFactories);

	Proxy.bUsingRenderingLODs = false;
	FStaticMeshRenderResources::InitVertexFactories(Proxy, Mesh);
	UTEST_NOT_NULL(TEXT("A proxy with its own LODs has a factory array"), Proxy.LODVertexFactories);
	UTEST_EQUAL(TEXT("A stripped LOD still has a slot"), Proxy.LODVertexFactories->Num(), 1);
	FStaticMeshRenderResources::ReleaseVertexFactories(RenderData);
	UTEST_NOT_NULL(TEXT("Release preserves the proxy's array"), Proxy.LODVertexFactories);

	// A load can replace the proxy's LODs without replacing the mesh's render data.
	Resources->FreeVertexFactories(Proxy);
	UTEST_NULL(TEXT("The proxy's vertex factories are freed independently"), Proxy.LODVertexFactories);
	Resources->FreeVertexFactories(Proxy);
	UTEST_NULL(TEXT("A repeated free leaves the proxy empty"), Proxy.LODVertexFactories);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshProxyVertexFactoryReleaseTest, "System.Engine.StaticMesh.ProxyVertexFactoryRelease",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshProxyVertexFactoryReleaseTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UTEST_NOT_NULL(TEXT("The engine cube loads"), Cube);
	FStaticMeshCompilingManager::Get().FinishCompilation({ Cube });
	if (!Cube->AreRenderingResourcesInitialized())
	{
		AddInfo(TEXT("Skipped: the cube has no initialized rendering resources."));
		return true;
	}
	FStaticMeshRenderData* CubeData = Cube->GetRenderData();
	UTEST_NOT_NULL(TEXT("The cube has render data"), CubeData);
	UTEST_TRUE(TEXT("The cube has a non-stripped LOD"), CubeData->LODResources.Num() > 0 && CubeData->LODResources[0].VertexBuffers.StaticMeshVertexBuffer.GetNumVertices() > 0);
	IStaticMeshRenderResources* Resources = Cast<IStaticMeshRenderResources>(Cube);
	UTEST_NOT_NULL(TEXT("The cube has render resources"), Resources);

	// Borrow the cube's initialized buffers. The proxy owns only its factories.
	FStaticMeshRenderData RenderData;
	RenderData.RayTracingProxy = new FStaticMeshRayTracingProxy;
	FStaticMeshRayTracingProxy& Proxy = *RenderData.RayTracingProxy;
	FStaticMeshRayTracingProxyLOD* LOD = new FStaticMeshRayTracingProxyLOD;
	LOD->bOwnsBuffers = false;
	LOD->VertexBuffers = &CubeData->LODResources[0].VertexBuffers;
	Proxy.LODs.Add(LOD);

	FStaticMeshRenderResources::InitVertexFactories(Proxy, Cube);
	FlushRenderingCommands();
	UTEST_NOT_NULL(TEXT("The proxy owns a factory array"), Proxy.LODVertexFactories);
	if (!TestTrue(TEXT("The proxy has a factory set"), !Proxy.LODVertexFactories->IsEmpty()))
	{
		Resources->FreeVertexFactories(RenderData);
		return false;
	}
	FStaticMeshVertexFactories& Factories = (*Proxy.LODVertexFactories)[0];
	TestTrue(TEXT("The vertex factory initializes"), Factories.VertexFactory.IsInitialized());
	TestTrue(TEXT("The override factory initializes"), Factories.VertexFactoryOverrideColorVertexBuffer.IsInitialized());

	FStaticMeshRenderResources::ReleaseVertexFactories(RenderData);
	FlushRenderingCommands();
	UTEST_NOT_NULL(TEXT("The array survives release"), Proxy.LODVertexFactories);
	TestFalse(TEXT("The vertex factory releases"), Factories.VertexFactory.IsInitialized());
	TestFalse(TEXT("The override factory releases"), Factories.VertexFactoryOverrideColorVertexBuffer.IsInitialized());
	if (Factories.VertexFactory.IsInitialized() || Factories.VertexFactoryOverrideColorVertexBuffer.IsInitialized())
	{
		// Keep a failed release assertion from destroying live render resources.
		Factories.ReleaseResources();
		FlushRenderingCommands();
	}
	Resources->FreeVertexFactories(RenderData);
	UTEST_NULL(TEXT("Freeing the render data frees its proxy's array"), Proxy.LODVertexFactories);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
