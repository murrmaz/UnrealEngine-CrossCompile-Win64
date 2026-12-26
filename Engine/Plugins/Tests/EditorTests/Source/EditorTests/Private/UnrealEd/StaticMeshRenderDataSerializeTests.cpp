// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/StaticMesh.h"
#include "Misc/AutomationTest.h"
#include "Misc/Crc.h"
#include "RayTracingGeometry.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

/**
 * Pins the bytes the static mesh render data writes in the editor's derived data format for a one-LOD render data built
 * by hand: without a ray tracing proxy, with a proxy that uses the rendering LODs, and with a proxy that has a LOD of its
 * own (its own buffers and offline BVH). Loading each and saving again gives the same bytes, and the loaded proxy points
 * at the right buffers. The render data is built from fixed data, not by the mesh build, so the pinned bytes change only
 * when the serialized format does.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshRenderDataSerializeTest, "Editor.Meshes.StaticMesh.SerializedRenderDataBytes", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace UE::Private::StaticMeshRenderDataSerializeTest
{

const TArray<FVector3f> Positions = { { 0.0f, 0.0f, 0.0f }, { 100.0f, 0.0f, 0.0f }, { 100.0f, 50.0f, 0.0f }, { 0.0f, 50.0f, 10.0f } };
const FVector2f UVs[4] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 0.5f }, { 0.0f, 0.5f } };

/** Four vertices with one UV channel, vertex colors, two triangles and one section over them. */
void BuildBuffers(FStaticMeshVertexBuffers& VertexBuffers, FRawStaticIndexBuffer& IndexBuffer, FStaticMeshSectionArray& Sections)
{
	VertexBuffers.PositionVertexBuffer.Init(Positions, /*bInNeedsCPUAccess=*/ true);
	VertexBuffers.StaticMeshVertexBuffer.Init(Positions.Num(), /*InNumTexCoords=*/ 1, /*bNeedsCPUAccess=*/ true);
	TArray<FColor> Colors;
	for (int32 VertexIndex = 0; VertexIndex < Positions.Num(); ++VertexIndex)
	{
		VertexBuffers.StaticMeshVertexBuffer.SetVertexTangents(VertexIndex, FVector3f(1.0f, 0.0f, 0.0f), FVector3f(0.0f, 1.0f, 0.0f), FVector3f(0.0f, 0.0f, 1.0f));
		VertexBuffers.StaticMeshVertexBuffer.SetVertexUV(VertexIndex, 0, UVs[VertexIndex]);
		Colors.Add(FColor(uint8(10 * VertexIndex), uint8(20 * VertexIndex), uint8(30 * VertexIndex), 255));
	}
	VertexBuffers.ColorVertexBuffer.InitFromColorArray(Colors);
	IndexBuffer.SetIndices({ 0, 1, 2, 0, 2, 3 }, EIndexBufferStride::Force16Bit);

	FStaticMeshSection& Section = Sections.AddDefaulted_GetRef();
	Section.MaterialIndex = 0;
	Section.FirstIndex = 0;
	Section.NumTriangles = 2;
	Section.MinVertexIndex = 0;
	Section.MaxVertexIndex = 3;
}

/** The ways the render data can carry a ray tracing proxy. */
enum class EProxy
{
	None,
	RenderingLODs,
	OwnLOD,
};

/** A one-LOD render data built from the fixed data, with the given proxy. */
void BuildRenderData(FStaticMeshRenderData& RenderData, EProxy Proxy)
{
	RenderData.AllocateLODResources(1);
	FStaticMeshLODResources& LOD = RenderData.LODResources[0];
	BuildBuffers(LOD.VertexBuffers, LOD.IndexBuffer, LOD.Sections);
	LOD.SourceMeshBounds = FBoxSphereBounds(FBox(FVector(0.0, 0.0, 0.0), FVector(100.0, 50.0, 10.0)));
	LOD.MaxDeviation = 0.25f;
	RenderData.LODEditorData[0].WedgeMap = { 0, 1, 2, 0, 2, 3 };
	RenderData.MaterialIndexToImportIndex = { 0 };
	RenderData.Bounds = LOD.SourceMeshBounds;
	RenderData.bLODsShareStaticLighting = true;

	if (Proxy == EProxy::RenderingLODs)
	{
		RenderData.InitializeRayTracingRepresentationFromRenderingLODs();
	}
	else if (Proxy == EProxy::OwnLOD)
	{
		RenderData.RayTracingProxy = new FStaticMeshRayTracingProxy();
		FStaticMeshRayTracingProxyLOD* ProxyLOD = new FStaticMeshRayTracingProxyLOD();
		RenderData.RayTracingProxy->LODs.Add(ProxyLOD);
		ProxyLOD->bOwnsBuffers = true;
		ProxyLOD->VertexBuffers = new FStaticMeshVertexBuffers();
		ProxyLOD->IndexBuffer = new FRawStaticIndexBuffer();
		ProxyLOD->Sections = new FStaticMeshSectionArray();
		BuildBuffers(*ProxyLOD->VertexBuffers, *ProxyLOD->IndexBuffer, *ProxyLOD->Sections);
		ProxyLOD->bOwnsRayTracingGeometry = true;
		ProxyLOD->RayTracingGeometry = new FRayTracingGeometry();
		for (int32 ByteIndex = 0; ByteIndex < 32; ++ByteIndex)
		{
			ProxyLOD->RayTracingGeometry->RawData.Add(uint8(7 * ByteIndex + 3));
		}
	}
}

/** Saves or loads the render data in the editor's derived data format. */
void SerializeRenderData(FArchive& Ar, FStaticMeshRenderData& RenderData, UStaticMesh* Owner)
{
	RenderData.Serialize(Ar, Owner, /*bCooked=*/ false);
}

/** One render data to write, and the bytes it must give. */
struct FCase
{
	const TCHAR* Name;
	EProxy Proxy;
	int32 ExpectedNum;
	uint32 ExpectedCrc;
};

} // namespace UE::Private::StaticMeshRenderDataSerializeTest

bool FStaticMeshRenderDataSerializeTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshRenderDataSerializeTest;

	UStaticMesh* Owner = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);

	const FCase Cases[] =
	{
		{ TEXT("No ray tracing proxy"), EProxy::None, /*ExpectedNum=*/ 626, /*ExpectedCrc=*/ 0x183e677a },
		{ TEXT("Proxy on the rendering LODs"), EProxy::RenderingLODs, /*ExpectedNum=*/ 684, /*ExpectedCrc=*/ 0xf37be979 },
		{ TEXT("Proxy with its own LOD"), EProxy::OwnLOD, /*ExpectedNum=*/ 1076, /*ExpectedCrc=*/ 0x19f30fc0 },
	};

	for (const FCase& Case : Cases)
	{
		FStaticMeshRenderData RenderData;
		BuildRenderData(RenderData, Case.Proxy);

		TArray<uint8> Bytes;
		{
			FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
			SerializeRenderData(Writer, RenderData, Owner);
		}
		const uint32 Crc = FCrc::MemCrc32(Bytes.GetData(), Bytes.Num());
		AddInfo(FString::Printf(TEXT("%s: %d bytes, CRC 0x%08x"), Case.Name, Bytes.Num(), Crc));
		TestEqual(FString::Printf(TEXT("%s: the render data writes the pinned number of bytes"), Case.Name), Bytes.Num(), Case.ExpectedNum);
		TestEqual(FString::Printf(TEXT("%s: the render data writes the pinned bytes"), Case.Name), Crc, Case.ExpectedCrc);

		FStaticMeshRenderData Loaded;
		{
			FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
			SerializeRenderData(Reader, Loaded, Owner);
			if (!TestFalse(FString::Printf(TEXT("%s: the bytes load"), Case.Name), Reader.IsError())
				|| !TestTrue(FString::Printf(TEXT("%s: loading reads all the bytes"), Case.Name), Reader.AtEnd()))
			{
				continue;
			}
		}
		if (!TestEqual(FString::Printf(TEXT("%s, loaded: one LOD"), Case.Name), Loaded.LODResources.Num(), 1))
		{
			continue;
		}
		const FStaticMeshLODResources& LoadedLOD = Loaded.LODResources[0];
		TestEqual(FString::Printf(TEXT("%s, loaded: two triangles"), Case.Name), LoadedLOD.GetNumTriangles(), 2);
		TestEqual(FString::Printf(TEXT("%s, loaded: four vertices"), Case.Name), LoadedLOD.GetNumVertices(), 4);
		TestEqual(FString::Printf(TEXT("%s, loaded: the bounds"), Case.Name), Loaded.Bounds.SphereRadius, RenderData.Bounds.SphereRadius);
		TestTrue(FString::Printf(TEXT("%s, loaded: the LODs share static lighting"), Case.Name), Loaded.bLODsShareStaticLighting);
		TestEqual(FString::Printf(TEXT("%s, loaded: the import material map"), Case.Name), Loaded.MaterialIndexToImportIndex, RenderData.MaterialIndexToImportIndex);
		TestEqual(FString::Printf(TEXT("%s, loaded: the wedge map"), Case.Name), Loaded.LODEditorData[0].WedgeMap, RenderData.LODEditorData[0].WedgeMap);

		const FStaticMeshRayTracingProxy* LoadedProxy = Loaded.RayTracingProxy;
		TestEqual(FString::Printf(TEXT("%s, loaded: a ray tracing proxy only when one was saved"), Case.Name), LoadedProxy != nullptr, Case.Proxy != EProxy::None);
		if (LoadedProxy != nullptr && TestEqual(FString::Printf(TEXT("%s, loaded: one proxy LOD"), Case.Name), LoadedProxy->LODs.Num(), 1))
		{
			const FStaticMeshRayTracingProxyLOD& LoadedProxyLOD = LoadedProxy->LODs[0];
			if (Case.Proxy == EProxy::RenderingLODs)
			{
				TestTrue(FString::Printf(TEXT("%s, loaded: the proxy uses the rendering LODs"), Case.Name), LoadedProxy->bUsingRenderingLODs);
				TestFalse(FString::Printf(TEXT("%s, loaded: the proxy LOD owns no buffers"), Case.Name), (bool)LoadedProxyLOD.bOwnsBuffers);
				TestTrue(FString::Printf(TEXT("%s, loaded: the proxy LOD points at the loaded LOD's buffers"), Case.Name),
					LoadedProxyLOD.VertexBuffers == &LoadedLOD.VertexBuffers && LoadedProxyLOD.IndexBuffer == &LoadedLOD.IndexBuffer && LoadedProxyLOD.Sections == &LoadedLOD.Sections);
			}
			else
			{
				TestFalse(FString::Printf(TEXT("%s, loaded: the proxy has LODs of its own"), Case.Name), LoadedProxy->bUsingRenderingLODs);
				TestTrue(FString::Printf(TEXT("%s, loaded: the proxy LOD owns its buffers and BVH"), Case.Name), LoadedProxyLOD.bOwnsBuffers && LoadedProxyLOD.bOwnsRayTracingGeometry);
				TestTrue(FString::Printf(TEXT("%s, loaded: the proxy LOD's buffers are inline"), Case.Name), (bool)LoadedProxyLOD.bBuffersInlined);
				const FStaticMeshVertexBuffers* ProxyVertexBuffers = LoadedProxyLOD.VertexBuffers;
				const FRawStaticIndexBuffer* ProxyIndexBuffer = LoadedProxyLOD.IndexBuffer;
				TestTrue(FString::Printf(TEXT("%s, loaded: the proxy LOD has its own buffers"), Case.Name), ProxyVertexBuffers != nullptr && ProxyIndexBuffer != nullptr);
				if (ProxyVertexBuffers != nullptr && ProxyIndexBuffer != nullptr)
				{
					TestEqual(FString::Printf(TEXT("%s, loaded: the proxy LOD's vertices"), Case.Name), (int32)ProxyVertexBuffers->PositionVertexBuffer.GetNumVertices(), 4);
					TestEqual(FString::Printf(TEXT("%s, loaded: the proxy LOD's indices"), Case.Name), ProxyIndexBuffer->GetNumIndices(), 6);
				}
				if (!RayTracing::ShouldForceRuntimeBLAS() && LoadedProxyLOD.RayTracingGeometry != nullptr)
				{
					TestEqual(FString::Printf(TEXT("%s, loaded: the proxy LOD's offline BVH"), Case.Name), LoadedProxyLOD.RayTracingGeometry->RawData.Num(), 32);
				}
			}
		}

		// A runtime BLAS setting drops the loaded offline BVH, so the resaved bytes only match without it.
		if (Case.Proxy != EProxy::OwnLOD || !RayTracing::ShouldForceRuntimeBLAS())
		{
			TArray<uint8> ResavedBytes;
			{
				FMemoryWriter Writer(ResavedBytes, /*bIsPersistent=*/ true);
				SerializeRenderData(Writer, Loaded, Owner);
			}
			TestTrue(FString::Printf(TEXT("%s: saving the loaded render data gives the same bytes"), Case.Name), ResavedBytes == Bytes);
		}
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
