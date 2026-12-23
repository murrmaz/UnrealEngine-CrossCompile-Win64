// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "MeshPaintVertexColorTransfer.h"
#include "MeshPaintVertexColors.h"
#include "Misc/AutomationTest.h"
#include "Rendering/ColorVertexBuffer.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshComponentLODInfo.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::MeshPaintingCore::Tests
{
	/** Transient static mesh actors in the editor world, destroyed with the scene. */
	class FVertexColorTransferScene
	{
	public:
		FVertexColorTransferScene()
		{
			World = (GEditor != nullptr) ? GEditor->GetEditorWorldContext().World() : nullptr;
			if (World != nullptr)
			{
				bLevelWasDirty = World->GetOutermost()->IsDirty();
			}
		}

		~FVertexColorTransferScene()
		{
			if (World == nullptr)
			{
				return;
			}
			for (AStaticMeshActor* Actor : Actors)
			{
				if (IsValid(Actor))
				{
					World->DestroyActor(Actor);
				}
			}
			World->GetOutermost()->SetDirtyFlag(bLevelWasDirty);
		}

		UStaticMeshComponent* AddComponent(UStaticMesh* InMesh)
		{
			if (World == nullptr || InMesh == nullptr)
			{
				return nullptr;
			}
			FActorSpawnParameters SpawnParameters;
			SpawnParameters.ObjectFlags = RF_Transient;
			AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>(AStaticMeshActor::StaticClass(), FTransform(FVector(1000.0 * Actors.Num(), 0.0, 0.0)), SpawnParameters);
			if (Actor == nullptr)
			{
				return nullptr;
			}
			Actors.Add(Actor);
			UStaticMeshComponent* Component = Actor->GetStaticMeshComponent();
			Component->SetMobility(EComponentMobility::Movable);
			Component->SetStaticMesh(InMesh);
			return Component;
		}

		UWorld* World = nullptr;

	private:
		TArray<AStaticMeshActor*> Actors;
		bool bLevelWasDirty = false;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorTransferCanPropagateTest, "Editor.MeshPainting.Core.VertexColorTransfer.CanPropagateCountsEveryComponent", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintVertexColorTransferCanPropagateTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingCore;

	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UStaticMesh* SphereMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	Tests::FVertexColorTransferScene Scene;
	UStaticMeshComponent* Painted = Scene.AddComponent(CubeMesh);
	UStaticMeshComponent* Unpainted = Scene.AddComponent(SphereMesh);
	if (Painted == nullptr || Unpainted == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no editor world or no basic shape mesh."));
		return true;
	}

	TestFalse(TEXT("Nothing painted, nothing to propagate"), CanPropagateVertexColorsToAsset({ Painted, Unpainted }, 0));

	FillInstanceColorDataForLOD(*Painted, 0, FColor::Red, FColor::White);
	TestTrue(TEXT("A painted component first counts"), CanPropagateVertexColorsToAsset({ Painted, Unpainted }, 0));
	TestTrue(TEXT("A painted component last counts"), CanPropagateVertexColorsToAsset({ Unpainted, Painted }, 0));

	RemoveComponentInstanceVertexColors(*Painted);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorTransferMeshlessTest, "Editor.MeshPainting.Core.VertexColorTransfer.PropagateSkipsMeshlessComponents", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintVertexColorTransferMeshlessTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingCore;

	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	Tests::FVertexColorTransferScene Scene;
	UStaticMeshComponent* Meshless = Scene.AddComponent(CubeMesh);
	if (Meshless == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no editor world or no cube mesh."));
		return true;
	}

	// Only the meshless component is propagated, so no engine asset is written.
	Meshless->SetStaticMesh(nullptr);
	PropagateVertexColorsToAsset({ Meshless });
	TestNull(TEXT("A component without a mesh is skipped"), Meshless->GetStaticMesh());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorTransferClipboardTest, "Editor.MeshPainting.Core.VertexColorTransfer.ClipboardRoundTrip", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintVertexColorTransferClipboardTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingCore;

	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	Tests::FVertexColorTransferScene Scene;
	UStaticMeshComponent* Source = Scene.AddComponent(CubeMesh);
	UStaticMeshComponent* Target = Scene.AddComponent(CubeMesh);
	if (Source == nullptr || Target == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no editor world or no cube mesh."));
		return true;
	}

	FillInstanceColorDataForLOD(*Source, 0, FColor::Green, FColor::White);

	FMeshPaintClipboard& Clipboard = GetMeshPaintClipboard();
	const TArray<FPerComponentVertexColorData> SavedColors = Clipboard.VertexColors;
	Clipboard.VertexColors.Reset();
	CopyVertexColors({ Source }, Clipboard.VertexColors);
	TestEqual(TEXT("One component was copied"), Clipboard.VertexColors.Num(), 1);
	TestTrue(TEXT("CanPaste finds the copied mesh"), CanPasteInstanceVertexColors({ Target }, Clipboard.VertexColors));

	PasteVertexColors({ Target }, Clipboard.VertexColors);
	const TArray<FColor> SourceColors = GetInstanceColorDataForLOD(*Source, 0);
	const TArray<FColor> TargetColors = GetInstanceColorDataForLOD(*Target, 0);
	TestTrue(TEXT("The source has colors"), SourceColors.Num() > 0);
	TestTrue(TEXT("The pasted colors equal the copied ones"), SourceColors == TargetColors);

	Clipboard.VertexColors = SavedColors;
	RemoveComponentInstanceVertexColors(*Source);
	RemoveComponentInstanceVertexColors(*Target);
	return true;
}

namespace UE::MeshPaintingCore::Tests
{
	/**
	 * A transient, built box mesh whose triangles each have their own three vertex instances. The builder's wedge
	 * map has an entry per triangle corner, so with no shared vertex instances it lines up with the vertex instances,
	 * which is what propagating colors through it needs. The mesh doesn't use Nanite, whose build has no wedge map.
	 */
	UStaticMesh* CreateBoxMeshWithUnsharedVertexInstances()
	{
		const FName MaterialSlotName(TEXT("TestMaterialSlot"));
		const float HalfSize = 50.0f;

		FMeshDescription MeshDescription;
		FStaticMeshAttributes Attributes(MeshDescription);
		Attributes.Register();

		const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
		Attributes.GetPolygonGroupMaterialSlotNames()[PolygonGroupID] = MaterialSlotName;

		// Corner I of the box is at -HalfSize or +HalfSize on X, Y and Z by bits 0, 1 and 2 of I.
		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		FVertexID Corners[8];
		for (int32 CornerIndex = 0; CornerIndex < 8; ++CornerIndex)
		{
			Corners[CornerIndex] = MeshDescription.CreateVertex();
			Positions[Corners[CornerIndex]] = FVector3f(
				(CornerIndex & 1) ? HalfSize : -HalfSize,
				(CornerIndex & 2) ? HalfSize : -HalfSize,
				(CornerIndex & 4) ? HalfSize : -HalfSize);
		}

		TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		const int32 Faces[6][4] = { { 0, 2, 6, 4 }, { 1, 5, 7, 3 }, { 0, 4, 5, 1 }, { 2, 3, 7, 6 }, { 0, 1, 3, 2 }, { 4, 6, 7, 5 } };
		const FVector2f FaceUVs[4] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
		const int32 FaceTriangles[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
		for (const int32 (&Face)[4] : Faces)
		{
			for (const int32 (&Triangle)[3] : FaceTriangles)
			{
				FVertexInstanceID TriangleInstances[3];
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					TriangleInstances[Corner] = MeshDescription.CreateVertexInstance(Corners[Face[Triangle[Corner]]]);
					UVs.Set(TriangleInstances[Corner], 0, FaceUVs[Triangle[Corner]]);
				}
				MeshDescription.CreateTriangle(PolygonGroupID, TriangleInstances);
			}
		}

		UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		Mesh->GetStaticMaterials().Add(FStaticMaterial(UMaterial::GetDefaultMaterial(MD_Surface), MaterialSlotName, MaterialSlotName));
		Mesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
		*Mesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0) = MoveTemp(MeshDescription);
		Mesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(0);
		UStaticMesh::FBuildParameters BuildParameters;
		BuildParameters.bInSilent = true;
		Mesh->Build(BuildParameters);
		return Mesh;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorTransferWedgeMapTest, "Editor.MeshPainting.Core.VertexColorTransfer.PropagateToMeshThroughWedgeMap", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintVertexColorTransferWedgeMapTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingCore;

	UStaticMesh* Mesh = Tests::CreateBoxMeshWithUnsharedVertexInstances();
	FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
	const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	const FMeshDescription* MeshDescription = Mesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
	if (!TestNotNull(TEXT("The mesh has render data"), RenderData)
		|| !TestNotNull(TEXT("The mesh has a mesh description"), MeshDescription)
		|| !TestEqual(TEXT("The mesh has one LOD"), RenderData->LODResources.Num(), 1)
		|| !TestEqual(TEXT("Every LOD has editor data"), RenderData->LODEditorData.Num(), RenderData->LODResources.Num())
		|| !TestEqual(TEXT("The build maps every vertex instance"), RenderData->LODEditorData[0].WedgeMap.Num(), MeshDescription->VertexInstances().Num()))
	{
		return false;
	}
	// Copied, since propagating may rebuild the render data
	const TArray<int32> WedgeMap = RenderData->LODEditorData[0].WedgeMap;

	// A distinct color per render vertex, so only a wedge map lookup gives each vertex instance its own vertex's color
	TArray<FColor> VertexColors;
	for (int32 VertexIndex = 0; VertexIndex < (int32)RenderData->LODResources[0].GetNumVertices(); ++VertexIndex)
	{
		VertexColors.Add(FColor(uint8(VertexIndex * 7), uint8(VertexIndex * 13), uint8(VertexIndex), 255));
	}
	UStaticMeshComponent* Component = NewObject<UStaticMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
	Component->SetLODDataCount(1, 1);
	FStaticMeshComponentLODInfo& LODInfo = Component->LODData[0];
	LODInfo.OverrideVertexColors = new FColorVertexBuffer();
	LODInfo.OverrideVertexColors->InitFromColorArray(VertexColors);
	TestTrue(TEXT("The colors are propagated"), PropagateColorsToRawMesh(*Mesh, 0, LODInfo));
	// The buffer was only filled on the CPU, never initialized as a render resource, so it is deleted directly.
	delete LODInfo.OverrideVertexColors;
	LODInfo.OverrideVertexColors = nullptr;

	FStaticMeshAttributes Attributes(*Mesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0));
	const TVertexInstanceAttributesConstRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
	int32 VertexInstanceIndex = 0;
	int32 NumWrongColors = 0;
	for (const FVertexInstanceID VertexInstanceID : Mesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0)->VertexInstances().GetElementIDs())
	{
		const int32 VertexIndex = WedgeMap[VertexInstanceIndex++];
		const FLinearColor Expected = (VertexIndex != INDEX_NONE) ? FLinearColor(VertexColors[VertexIndex]) : FLinearColor::White;
		NumWrongColors += Colors[VertexInstanceID].Equals(FVector4f(Expected), 1.e-6f) ? 0 : 1;
	}
	TestEqual(TEXT("Every vertex instance has the color of its render vertex"), NumWrongColors, 0);
	return true;
}

#endif
