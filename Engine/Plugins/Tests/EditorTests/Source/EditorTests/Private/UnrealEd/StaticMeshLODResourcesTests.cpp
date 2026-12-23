// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshLODResources.h"
#include "Engine/StaticMesh.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "RenderingThread.h"
#include "Serialization/ArchiveSavePackageData.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshResources.h"
#include "UObject/ArchiveCookContext.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

/**
 * Checks FStaticMeshLODResources from its own header: the index buffer settings it reports match their console
 * variables and decide what the mesh builds and the derived data key it builds under, the area-weighted samplers
 * a build fills, a LOD's buffers and samplers surviving a save and load of the render data, and a streamed LOD's
 * buffers coming back from its cooked bulk data when an editor loads cooked-for-editor render data.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshLODResourcesTest, "Editor.Meshes.StaticMesh.LODResources", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace UE::Private::StaticMeshLODResourcesTest
{

/** A Size by Size square on the XY plane, made of two triangles in one section. */
FMeshDescription CreateSquare(float Size, FName MaterialSlotName)
{
	FMeshDescription MeshDescription;
	FStaticMeshAttributes Attributes(MeshDescription);
	Attributes.Register();

	const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
	Attributes.GetPolygonGroupMaterialSlotNames()[PolygonGroupID] = MaterialSlotName;

	TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
	const FVector2f CornerUVs[4] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
	FVertexID Corners[4];
	for (int32 CornerIndex = 0; CornerIndex < 4; ++CornerIndex)
	{
		Corners[CornerIndex] = MeshDescription.CreateVertex();
		Positions[Corners[CornerIndex]] = FVector3f(CornerUVs[CornerIndex].X * Size, CornerUVs[CornerIndex].Y * Size, 0.0f);
	}

	TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
	const int32 Triangles[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
	for (const int32 (&Triangle)[3] : Triangles)
	{
		FVertexInstanceID TriangleInstances[3];
		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			TriangleInstances[Corner] = MeshDescription.CreateVertexInstance(Corners[Triangle[Corner]]);
			UVs.Set(TriangleInstances[Corner], 0, CornerUVs[Triangle[Corner]]);
		}
		MeshDescription.CreateTriangle(PolygonGroupID, TriangleInstances);
	}
	return MeshDescription;
}

/** Checks LOD's area-weighted samplers against the square: one section of two triangles, Size * Size in area. */
void TestSamplers(FAutomationTestBase& Test, const TCHAR* What, const FStaticMeshLODResources& LOD, float Size)
{
	if (!Test.TestEqual(FString::Printf(TEXT("%s: one section"), What), LOD.Sections.Num(), 1)
		|| !Test.TestEqual(FString::Printf(TEXT("%s: a triangle sampler per section"), What), LOD.AreaWeightedSectionSamplers.Num(), LOD.Sections.Num()))
	{
		return;
	}
	Test.TestEqual(FString::Printf(TEXT("%s: the section sampler has an entry per section"), What), LOD.AreaWeightedSampler.GetNumEntries(), LOD.Sections.Num());
	Test.TestEqual(FString::Printf(TEXT("%s: the triangle sampler has an entry per triangle"), What), LOD.AreaWeightedSectionSamplers[0].GetNumEntries(), 2);
	Test.TestEqual(FString::Printf(TEXT("%s: the triangle weights add up to the area"), What), LOD.AreaWeightedSectionSamplers[0].GetTotalWeight(), Size * Size, 1.e-2f);
}

} // namespace UE::Private::StaticMeshLODResourcesTest

bool FStaticMeshLODResourcesTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::StaticMeshLODResourcesTest;

	const float Size = 100.0f;
	const FName MaterialSlotName(TEXT("TestMaterialSlot"));

	// The settings the LOD resources report are their console variables.
	const bool bDepthOnly = FStaticMeshLODResources::AreDepthOnlyIndexBuffersEnabled();
	const bool bReversed = FStaticMeshLODResources::AreReversedIndexBuffersEnabled();
	{
		IConsoleVariable* DepthOnlyCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SupportDepthOnlyIndexBuffers"));
		IConsoleVariable* ReversedCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SupportReversedIndexBuffers"));
		UTEST_NOT_NULL(TEXT("r.SupportDepthOnlyIndexBuffers exists"), DepthOnlyCVar);
		UTEST_NOT_NULL(TEXT("r.SupportReversedIndexBuffers exists"), ReversedCVar);
		TestEqual(TEXT("The depth-only setting is r.SupportDepthOnlyIndexBuffers"), bDepthOnly, DepthOnlyCVar->GetInt() != 0);
		TestEqual(TEXT("The reversed setting is r.SupportReversedIndexBuffers"), bReversed, ReversedCVar->GetInt() != 0);
	}

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	StaticMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
	*StaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0) = CreateSquare(Size, MaterialSlotName);
	StaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0);

	// Building from a mesh description makes the depth-only and reversed index buffers only when the settings ask for them.
	{
		TRefCountPtr<FStaticMeshLODResources> LOD = new FStaticMeshLODResources(/*bAddRef=*/ false);
		StaticMesh->BuildFromMeshDescription(*StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0), *LOD);
		TestEqual(TEXT("Built from a mesh description: two triangles"), LOD->GetNumTriangles(), 2);
		TestTrue(TEXT("Built from a mesh description: has vertices"), LOD->GetNumVertices() > 0);
		TestEqual(TEXT("Built from a mesh description: depth-only indices follow the setting"), (bool)LOD->bHasDepthOnlyIndices, bDepthOnly);
		TestEqual(TEXT("Built from a mesh description: reversed indices follow the setting"), (bool)LOD->bHasReversedIndices, bReversed);
		TestEqual(TEXT("Built from a mesh description: the depth-only index buffer holds the triangles only when the setting asks for it"),
			(int32)LOD->DepthOnlyIndexBuffer.GetNumIndices(), bDepthOnly ? LOD->IndexBuffer.GetNumIndices() : 0);
		const int32 NumReversedIndices = LOD->AdditionalIndexBuffers ? (int32)LOD->AdditionalIndexBuffers->ReversedIndexBuffer.GetNumIndices() : 0;
		TestEqual(TEXT("Built from a mesh description: the reversed index buffer holds the triangles only when the setting asks for it"),
			NumReversedIndices, bReversed ? LOD->IndexBuffer.GetNumIndices() : 0);

		// When the buffers are made, each depth-only index is a vertex at the same position, and each reversed triangle has its winding flipped.
		const FPositionVertexBuffer& Positions = LOD->VertexBuffers.PositionVertexBuffer;
		const int32 NumIndices = LOD->IndexBuffer.GetNumIndices();
		if (bDepthOnly && LOD->DepthOnlyIndexBuffer.GetNumIndices() == NumIndices)
		{
			int32 NumWrongDepthOnly = 0;
			for (int32 Index = 0; Index < NumIndices; ++Index)
			{
				const uint32 DepthOnlyVertex = LOD->DepthOnlyIndexBuffer.GetIndex(Index);
				const uint32 Vertex = LOD->IndexBuffer.GetIndex(Index);
				const bool bInRange = DepthOnlyVertex < Positions.GetNumVertices() && Vertex < Positions.GetNumVertices();
				NumWrongDepthOnly += (bInRange && Positions.VertexPosition(DepthOnlyVertex) == Positions.VertexPosition(Vertex)) ? 0 : 1;
			}
			TestEqual(TEXT("Built from a mesh description: every depth-only index is at its triangle corner's position"), NumWrongDepthOnly, 0);
		}
		if (bReversed && NumReversedIndices == NumIndices)
		{
			const FRawStaticIndexBuffer& Reversed = LOD->AdditionalIndexBuffers->ReversedIndexBuffer;
			int32 NumWrongReversed = 0;
			for (int32 Index = 0; Index + 2 < NumIndices; Index += 3)
			{
				NumWrongReversed += (Reversed.GetIndex(Index) == LOD->IndexBuffer.GetIndex(Index + 2)
					&& Reversed.GetIndex(Index + 1) == LOD->IndexBuffer.GetIndex(Index + 1)
					&& Reversed.GetIndex(Index + 2) == LOD->IndexBuffer.GetIndex(Index)) ? 0 : 1;
			}
			TestEqual(TEXT("Built from a mesh description: every reversed triangle has its winding flipped"), NumWrongReversed, 0);
		}
		FResourceSizeEx ResourceSize(EResourceSizeMode::Exclusive);
		LOD->GetResourceSizeEx(ResourceSize);
		TestTrue(TEXT("Built from a mesh description: the LOD reports its buffers' memory"), ResourceSize.GetTotalMemoryBytes() > 0);

		// Streaming adds and removes a LOD's buffers from the memory stats.
		LOD->IncrementMemoryStats();
		LOD->DecrementMemoryStats();
	}

	// A build with uniform sampling fills the samplers, and builds under a key that carries the index buffer settings.
	StaticMesh->bSupportUniformlyDistributedSampling = true;
	{
		UStaticMesh::FBuildParameters BuildParameters;
		BuildParameters.bInSilent = true;
		StaticMesh->Build(BuildParameters);
		FStaticMeshCompilingManager::Get().FinishCompilation({ StaticMesh });
	}
	FStaticMeshRenderData* RenderData = StaticMesh->GetRenderData();
	UTEST_NOT_NULL(TEXT("The mesh has render data"), RenderData);
	UTEST_EQUAL(TEXT("The mesh has one LOD"), RenderData->LODResources.Num(), 1);
	const FString IndexBufferKeyPart = FString::Printf(TEXT("_IB%x"), (bDepthOnly ? 1 : 0) | (bReversed ? 2 : 0));
	TestTrue(FString::Printf(TEXT("The derived data key carries the index buffer settings (%s)"), *IndexBufferKeyPart), StaticMesh->GetPartial<FStaticMeshBuildEvents>().GetRenderDataDerivedDataKey().Contains(IndexBufferKeyPart));
	const FStaticMeshLODResources& BuiltLOD = RenderData->LODResources[0];
	TestSamplers(*this, TEXT("Built"), BuiltLOD, Size);

	// An editor keeps the built LOD's buffers on the CPU, so the render data counts at least their indices and positions as overhead.
	const SIZE_T MinCPUOverhead = (SIZE_T)BuiltLOD.IndexBuffer.GetNumIndices() * (BuiltLOD.IndexBuffer.Is32Bit() ? 4 : 2)
		+ (SIZE_T)BuiltLOD.VertexBuffers.PositionVertexBuffer.GetNumVertices() * BuiltLOD.VertexBuffers.PositionVertexBuffer.GetStride();
	TestTrue(TEXT("Built: the CPU-accessible buffers count as memory overhead"), MinCPUOverhead > 0 && RenderData->GetCPUAccessMemoryOverhead() >= MinCPUOverhead);

	// The derived data cache's format carries the LOD's buffers and samplers, and saving the loaded copy gives the same bytes.
	// The build queued the render resources' init; let it finish before reading the buffers.
	FlushRenderingCommands();
	TArray<uint8> Bytes;
	{
		FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
		UE::StaticMesh::FRenderDataEngine::Serialize(*RenderData, Writer, StaticMesh, /*bCooked=*/ false);
	}
	FStaticMeshRenderData Loaded;
	{
		FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
		UE::StaticMesh::FRenderDataEngine::Serialize(Loaded, Reader, StaticMesh, /*bCooked=*/ false);
		UTEST_FALSE(TEXT("The saved render data loads"), Reader.IsError());
		UTEST_TRUE(TEXT("Loading reads all the saved bytes"), Reader.AtEnd());
	}
	UTEST_EQUAL(TEXT("Loaded: one LOD"), Loaded.LODResources.Num(), 1);
	const FStaticMeshLODResources& LoadedLOD = Loaded.LODResources[0];
	TestEqual(TEXT("Loaded: same triangle count"), LoadedLOD.GetNumTriangles(), BuiltLOD.GetNumTriangles());
	TestEqual(TEXT("Loaded: same vertex count"), LoadedLOD.GetNumVertices(), BuiltLOD.GetNumVertices());
	TestEqual(TEXT("Loaded: same UV channel count"), LoadedLOD.GetNumTexCoords(), BuiltLOD.GetNumTexCoords());
	TestEqual(TEXT("Loaded: same buffers size"), LoadedLOD.BuffersSize, BuiltLOD.BuffersSize);
	TestTrue(TEXT("Loaded: the buffers are inline"), (bool)LoadedLOD.bBuffersInlined);
	if (TestEqual(TEXT("Loaded: same position count"), LoadedLOD.VertexBuffers.PositionVertexBuffer.GetNumVertices(), BuiltLOD.VertexBuffers.PositionVertexBuffer.GetNumVertices()))
	{
		int32 NumMovedVertices = 0;
		for (uint32 VertexIndex = 0; VertexIndex < BuiltLOD.VertexBuffers.PositionVertexBuffer.GetNumVertices(); ++VertexIndex)
		{
			NumMovedVertices += LoadedLOD.VertexBuffers.PositionVertexBuffer.VertexPosition(VertexIndex) == BuiltLOD.VertexBuffers.PositionVertexBuffer.VertexPosition(VertexIndex) ? 0 : 1;
		}
		TestEqual(TEXT("Loaded: every vertex keeps its position"), NumMovedVertices, 0);
	}
	TestSamplers(*this, TEXT("Loaded"), LoadedLOD, Size);
	{
		TArray<uint8> ResavedBytes;
		FMemoryWriter Writer(ResavedBytes, /*bIsPersistent=*/ true);
		UE::StaticMesh::FRenderDataEngine::Serialize(Loaded, Writer, StaticMesh, /*bCooked=*/ false);
		TestTrue(TEXT("Saving the loaded render data gives the same bytes"), ResavedBytes == Bytes);
	}

	// Streaming discards a LOD's CPU copies once they are on the GPU. The editor keeps the index arrays' memory (only cooked
	// platforms free it), but the discarded index buffers stop allowing CPU access. The test mesh is transient, so this is
	// done last on its built LOD.
	{
		FStaticMeshLODResources& DiscardedLOD = RenderData->LODResources[0];
		TestTrue(TEXT("Built: the index buffer allows CPU access"), DiscardedLOD.IndexBuffer.GetAllowCPUAccess());
		DiscardedLOD.DiscardCPUData();
		TestFalse(TEXT("Discarded: the index buffer no longer allows CPU access"), DiscardedLOD.IndexBuffer.GetAllowCPUAccess());
		TestFalse(TEXT("Discarded: the depth-only index buffer no longer allows CPU access"), DiscardedLOD.DepthOnlyIndexBuffer.GetAllowCPUAccess());
	}

	// A cook writes a streamed LOD's buffers as bulk data. An editor loading cooked-for-editor content reads them back
	// from that bulk data, after clearing what the LOD reported, so the loaded LOD has the cooked buffers.
	if (const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().FindTargetPlatform(TEXT("Windows")))
	{
		// LODs only stream with r.MeshStreaming on and the mesh's LOD streaming enabled; the engine defaults
		// leave both off, so turn them on for this cook and put them back afterwards.
		IConsoleVariable* MeshStreaming = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MeshStreaming"));
		UTEST_NOT_NULL(TEXT("r.MeshStreaming exists"), MeshStreaming);
		const int32 OldMeshStreaming = MeshStreaming->GetInt();
		MeshStreaming->Set(1, ECVF_SetByCode);
		ON_SCOPE_EXIT { MeshStreaming->Set(OldMeshStreaming, ECVF_SetByCode); };
		FProperty* LODStreamingProperty = FindFProperty<FProperty>(UStaticMesh::StaticClass(), TEXT("LODStreaming"));
		UTEST_NOT_NULL(TEXT("UStaticMesh has a LODStreaming property"), LODStreamingProperty);

		// Two squares, the first streamed.
		UStaticMesh* StreamedMesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		StreamedMesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
		StreamedMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(2);
		for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
		{
			*StreamedMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(LODIndex) = CreateSquare(Size / (LODIndex + 1), MaterialSlotName);
			StreamedMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(LODIndex);
		}
		StreamedMesh->GetNumStreamedLODs().Default = 1;
		*LODStreamingProperty->ContainerPtrToValuePtr<EStaticMeshLODStreaming>(StreamedMesh) = EStaticMeshLODStreaming::Enabled;
		{
			UStaticMesh::FBuildParameters BuildParameters;
			BuildParameters.bInSilent = true;
			StreamedMesh->Build(BuildParameters);
			FStaticMeshCompilingManager::Get().FinishCompilation({ StreamedMesh });
		}

		FStaticMeshRenderData& CookedRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(StreamedMesh, TargetPlatform);
		UTEST_EQUAL(TEXT("Cooked: two LODs"), CookedRenderData.LODResources.Num(), 2);
		FlushRenderingCommands();
		TArray<uint8> CookedBytes;
		{
			FMemoryWriter Writer(CookedBytes, /*bIsPersistent=*/ true);
			UPackage* Package = StreamedMesh->GetPackage();
			FObjectSaveContextData SaveContextData(Package, TargetPlatform, TEXT(""), SAVE_None);
			FObjectSavePackageSerializeContext SerializeContext(SaveContextData);
			FArchiveCookContext CookContext(Package, UE::Cook::ECookType::ByTheBook, UE::Cook::ECookingDLC::No, TargetPlatform, nullptr);
			FArchiveSavePackageData SavePackageData(SerializeContext, TargetPlatform, &CookContext);
			Writer.SetSavePackageData(&SavePackageData);
			UE::StaticMesh::FRenderDataEngine::Serialize(CookedRenderData, Writer, StreamedMesh, /*bCooked=*/ true);
		}

		// The loading mesh is in a package cooked for the editor. The cook for Windows left out editor-only data,
		// so the reader skips it as a cooked package's loader does.
		UPackage* CookedForEditorPackage = CreatePackage(*MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/StaticMeshLODResourcesTestCookedForEditor")).ToString());
		CookedForEditorPackage->SetFlags(RF_Transient);
		CookedForEditorPackage->bIsCookedForEditor = true;
		UStaticMesh* CookedForEditorMesh = NewObject<UStaticMesh>(CookedForEditorPackage, NAME_None, RF_Transient);
		FStaticMeshRenderData CookedLoaded;
		{
			FMemoryReader Reader(CookedBytes, /*bIsPersistent=*/ true);
			Reader.SetFilterEditorOnly(true);
			UE::StaticMesh::FRenderDataEngine::Serialize(CookedLoaded, Reader, CookedForEditorMesh, /*bCooked=*/ true);
			UTEST_FALSE(TEXT("The cooked render data loads in the editor"), Reader.IsError());
			TestTrue(TEXT("Loading the cooked render data reads all the saved bytes"), Reader.AtEnd());
		}
		UTEST_EQUAL(TEXT("Cooked, loaded: two LODs"), CookedLoaded.LODResources.Num(), 2);
		const FStaticMeshLODResources& CookedLOD = CookedRenderData.LODResources[0];
		const FStaticMeshLODResources& CookedLoadedLOD = CookedLoaded.LODResources[0];
		TestFalse(TEXT("Cooked, loaded: the first LOD streams"), (bool)CookedLoadedLOD.bBuffersInlined);
		TestEqual(TEXT("Cooked, loaded: same triangle count"), CookedLoadedLOD.GetNumTriangles(), CookedLOD.GetNumTriangles());
		TestEqual(TEXT("Cooked, loaded: same buffers size"), CookedLoadedLOD.BuffersSize, CookedLOD.BuffersSize);
		const FPositionVertexBuffer& CookedPositions = CookedLOD.VertexBuffers.PositionVertexBuffer;
		const FPositionVertexBuffer& LoadedPositions = CookedLoadedLOD.VertexBuffers.PositionVertexBuffer;
		if (TestEqual(TEXT("Cooked, loaded: the streamed buffers are read back"), LoadedPositions.GetNumVertices(), CookedPositions.GetNumVertices())
			&& TestTrue(TEXT("Cooked, loaded: the LOD has vertices"), LoadedPositions.GetNumVertices() > 0))
		{
			int32 NumMovedVertices = 0;
			for (uint32 VertexIndex = 0; VertexIndex < CookedPositions.GetNumVertices(); ++VertexIndex)
			{
				NumMovedVertices += LoadedPositions.VertexPosition(VertexIndex) == CookedPositions.VertexPosition(VertexIndex) ? 0 : 1;
			}
			TestEqual(TEXT("Cooked, loaded: every vertex keeps its position"), NumMovedVertices, 0);
		}
		if (TestEqual(TEXT("Cooked, loaded: same index count"), CookedLoadedLOD.IndexBuffer.GetNumIndices(), CookedLOD.IndexBuffer.GetNumIndices()))
		{
			int32 NumWrongIndices = 0;
			for (int32 Index = 0; Index < CookedLOD.IndexBuffer.GetNumIndices(); ++Index)
			{
				NumWrongIndices += CookedLoadedLOD.IndexBuffer.GetIndex(Index) == CookedLOD.IndexBuffer.GetIndex(Index) ? 0 : 1;
			}
			TestEqual(TEXT("Cooked, loaded: every index is the cooked one"), NumWrongIndices, 0);
		}
	}
	else
	{
		AddInfo(TEXT("No Windows target platform in this editor, so the cooked-for-editor load isn't checked."));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
