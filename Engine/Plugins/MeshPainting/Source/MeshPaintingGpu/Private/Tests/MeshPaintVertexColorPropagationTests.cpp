// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "ImageCore.h"
#include "MeshPaintGpuUtils.h"
#include "MeshPaintVertexColorPropagation.h"
#include "Misc/AutomationTest.h"
#include "Tests/ScopedTestTransactionBuffer.h"
#include "Rendering/ColorVertexBuffer.h"
#include "RenderingThread.h"
#include "StaticMeshComponentLODInfo.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshResources.h"
#include "Tests/MeshPaintGpuTestUtils.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::MeshPaintingGpu::Tests::VertexColorPropagation
{
	using namespace UE::MeshPaintingGpu::Tests;

	/** True when every override vertex color of the LOD is within InTolerance 8 bit steps of InExpected, and there is one per vertex. */
	static bool AreAllOverrideColorsNear(FAutomationTestBase& InOutTest, UStaticMeshComponent const& InComponent, const int32 InLODIndex, FColor const& InExpected, const int32 InTolerance)
	{
		if (!InComponent.LODData.IsValidIndex(InLODIndex) || InComponent.LODData[InLODIndex].OverrideVertexColors == nullptr)
		{
			InOutTest.AddError(FString::Printf(TEXT("LOD %d has no override vertex colors"), InLODIndex));
			return false;
		}
		FColorVertexBuffer const& Colors = *InComponent.LODData[InLODIndex].OverrideVertexColors;
		const int32 NumVertices = (int32)InComponent.GetStaticMesh()->GetRenderData()->LODResources[InLODIndex].GetNumVertices();
		if ((int32)Colors.GetNumVertices() != NumVertices)
		{
			InOutTest.AddError(FString::Printf(TEXT("LOD %d has %d override colors for %d vertices"), InLODIndex, Colors.GetNumVertices(), NumVertices));
			return false;
		}
		for (int32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			if (!IsNearColor(Colors.VertexColor(VertexIndex), InExpected, InTolerance))
			{
				InOutTest.AddError(FString::Printf(TEXT("LOD %d vertex %d is %s, expected %s"), InLODIndex, VertexIndex, *Colors.VertexColor(VertexIndex).ToString(), *InExpected.ToString()));
				return false;
			}
		}
		return true;
	}

	static UStaticMesh* MakeTwoLodMesh()
	{
		FTestGeometryStorage Lod0Storage;
		FTestGeometryStorage Lod1Storage;
		const FUVAtlasGeometry Lod0 = MakeBoxGeometry(Lod0Storage);
		const FUVAtlasGeometry Lod1 = MakeFragmentedGeometry(FIntPoint(64, 64), 6.0f, 2.0f, Lod1Storage);
		return MakeTwoLodTestStaticMesh(Lod0, Lod1);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorPropagationSampleTest, "Editor.MeshPainting.Gpu.VertexColorPropagation.Sample", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintVertexColorPropagationSampleTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingCore;

	FImage Image(2, 1, ERawImageFormat::RGBA32F, EGammaSpace::Linear);
	Image.AsRGBA32F()[0] = FLinearColor::Black;
	Image.AsRGBA32F()[1] = FLinearColor::White;
	const FLinearColor Grey(0.5f, 0.5f, 0.5f, 1.0f);

	TestTrue(TEXT("Halfway between the texel centres is the mean"), SampleImageBilinear(Image, FVector2f(0.5f, 0.5f), TA_Clamp, TA_Clamp).Equals(Grey, 1.e-5f));
	TestTrue(TEXT("A texel centre is the texel exactly"), SampleImageBilinear(Image, FVector2f(0.25f, 0.5f), TA_Clamp, TA_Clamp).Equals(FLinearColor::Black, 1.e-5f));
	TestTrue(TEXT("Clamp stops at the edge texel"), SampleImageBilinear(Image, FVector2f(0.0f, 0.5f), TA_Clamp, TA_Clamp).Equals(FLinearColor::Black, 1.e-5f));
	TestTrue(TEXT("Wrap blends with the opposite edge"), SampleImageBilinear(Image, FVector2f(0.0f, 0.5f), TA_Wrap, TA_Clamp).Equals(Grey, 1.e-5f));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorPropagationEveryLodTest, "Editor.MeshPainting.Gpu.VertexColorPropagation.EveryLod", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintVertexColorPropagationEveryLodTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu::Tests;
	using namespace UE::MeshPaintingGpu::Tests::VertexColorPropagation;

	UStaticMesh* Mesh = MakeTwoLodMesh();
	if (!TestNotNull(TEXT("The two LOD mesh builds"), Mesh) || !TestEqual(TEXT("The mesh has two LODs"), Mesh->GetRenderData()->LODResources.Num(), 2))
	{
		return false;
	}
	const FColor Paint(200, 100, 50, 255);
	FTestPaintScene Scene(Mesh, MakeTestTexture(FIntPoint(4, 4), [Paint](const int32, const int32) { return Paint; }));
	if (!TestTrue(TEXT("The scene is set up"), Scene.IsValid()))
	{
		return false;
	}

	TestTrue(TEXT("Propagation succeeds"), UE::MeshPaintingCore::PropagateMeshPaintTextureToVertexColors(*Scene.Component));
	AreAllOverrideColorsNear(*this, *Scene.Component, 0, Paint, 0);
	AreAllOverrideColorsNear(*this, *Scene.Component, 1, Paint, 0);
	TestTrue(TEXT("The LODs keep their own colors"), Scene.Component->bCustomOverrideVertexColorPerLOD);

	// A LOD without vertices.
	{
		FTestGeometryStorage Lod0Storage;
		const UE::MeshPaintingGpu::FUVAtlasGeometry Lod0 = MakeBoxGeometry(Lod0Storage);
		const UE::MeshPaintingGpu::FUVAtlasGeometry Empty;
		UStaticMesh* EmptyLodMesh = MakeTwoLodTestStaticMesh(Lod0, Empty);
		if (EmptyLodMesh == nullptr || EmptyLodMesh->GetRenderData()->LODResources.Num() < 2 || EmptyLodMesh->GetRenderData()->LODResources[1].GetNumVertices() != 0)
		{
			AddInfo(TEXT("The mesh build does not keep an empty LOD, so the case can't be set up."));
		}
		else
		{
			FTestPaintScene EmptyLodScene(EmptyLodMesh, MakeTestTexture(FIntPoint(4, 4), [](const int32, const int32) { return FColor(10, 20, 30, 255); }));
			if (TestTrue(TEXT("The scene is set up"), EmptyLodScene.IsValid()))
			{
				TestTrue(TEXT("Propagation succeeds"), UE::MeshPaintingCore::PropagateMeshPaintTextureToVertexColors(*EmptyLodScene.Component));
				AreAllOverrideColorsNear(*this, *EmptyLodScene.Component, 0, FColor(10, 20, 30, 255), 0);
			}
		}
	}

	// A component without a mesh paint texture.
	{
		FTestPaintScene NoTextureScene(MakeTwoLodMesh(), TConstArrayView<UMaterialInterface*>());
		if (TestNotNull(TEXT("The scene has a component"), NoTextureScene.Component))
		{
			const int32 NumLODData = NoTextureScene.Component->LODData.Num();
			TestFalse(TEXT("Nothing to propagate without a mesh paint texture"), UE::MeshPaintingCore::PropagateMeshPaintTextureToVertexColors(*NoTextureScene.Component));
			TestEqual(TEXT("The LOD data is unchanged"), NoTextureScene.Component->LODData.Num(), NumLODData);
			for (FStaticMeshComponentLODInfo const& LODInfo : NoTextureScene.Component->LODData)
			{
				TestNull(TEXT("No override colors were made"), LODInfo.OverrideVertexColors);
			}
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorPropagationDerivedDataKeyTest, "Editor.MeshPainting.Gpu.VertexColorPropagation.DerivedDataKey", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintVertexColorPropagationDerivedDataKeyTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu::Tests;
	using namespace UE::MeshPaintingGpu::Tests::VertexColorPropagation;

	UStaticMesh* Mesh = MakeTwoLodMesh();
	FTestPaintScene Scene(Mesh, MakeTestTexture(FIntPoint(4, 4), [](const int32, const int32) { return FColor(10, 20, 30, 255); }));
	if (!TestTrue(TEXT("The scene is set up"), Scene.IsValid()))
	{
		return false;
	}
	// A stale key makes PostLoad remap the colors by position, which merges the colors of vertices on a UV seam.
	Scene.Component->StaticMeshDerivedDataKey = TEXT("Stale");
	TestTrue(TEXT("Propagation succeeds"), UE::MeshPaintingCore::PropagateMeshPaintTextureToVertexColors(*Scene.Component));
	TestEqual(TEXT("The component's key matches the mesh after propagation"), Scene.Component->StaticMeshDerivedDataKey, Mesh->GetPartial<FStaticMeshDerivedData>().GetRenderDataDerivedDataKey());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorPropagationLinearValueTest, "Editor.MeshPainting.Gpu.VertexColorPropagation.LinearValue", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintVertexColorPropagationLinearValueTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu::Tests;
	using namespace UE::MeshPaintingGpu::Tests::VertexColorPropagation;

	// The material reads the linear value of an sRGB texture, and vertex colors are read as linear.
	const FLinearColor Linear = FLinearColor::FromSRGBColor(FColor(128, 128, 128, 255));
	FTestPaintScene Scene(MakeTwoLodMesh(), MakeTestTextureOfFormat(FIntPoint(4, 4), TSF_BGRA8, Linear, true));
	if (!TestTrue(TEXT("The scene is set up"), Scene.IsValid()))
	{
		return false;
	}

	TestTrue(TEXT("Propagation succeeds"), UE::MeshPaintingCore::PropagateMeshPaintTextureToVertexColors(*Scene.Component));
	AreAllOverrideColorsNear(*this, *Scene.Component, 0, Linear.ToFColor(false), 1);
	return true;
}

namespace UE::MeshPaintingGpu::Tests::VertexColorPropagation
{
	/** A Texture Color stroke over the whole plane of InScene, ended with an action that propagates and records the components it got. */
	static void RunPropagatingStroke(FTestPaintScene& InOutScene, TArray<UMeshComponent*> const& InComponents, const bool bInDab, TArray<UMeshComponent*>& OutCommitted, bool& bOutCalled)
	{
		FMeshPaintStroke Stroke(InComponents, EMeshPaintStrokeTarget::MeshPaintTexture, MakeHardBrush(200.0f), INVTEXT("Propagation test stroke"));
		if (bInDab)
		{
			FMeshPaintDab Dab;
			Dab.Location = InOutScene.Component->GetComponentLocation();
			Dab.Normal = FVector::UpVector;
			Dab.Tangent = FVector::ForwardVector;
			Stroke.ApplyDab(Dab);
		}
		Stroke.End([&OutCommitted, &bOutCalled](TConstArrayView<UMeshComponent*> InPainted)
		{
			bOutCalled = true;
			OutCommitted = TArray<UMeshComponent*>(InPainted);
			for (UMeshComponent* Component : InPainted)
			{
				UE::MeshPaintingCore::PropagateMeshPaintTextureToVertexColors(*CastChecked<UStaticMeshComponent>(Component));
			}
		});
		FlushRenderingCommands();
	}

	static void TestUndoWithStroke(FAutomationTestBase& InOutTest, const TCHAR* InBackendName)
	{
		FTestPaintScene Scene;
		if (!InOutTest.TestTrue(FString::Printf(TEXT("%s: the scene is set up"), InBackendName), Scene.IsValid()))
		{
			return;
		}
		const FImage Before = GetSourceImage(Scene.Component->GetMeshPaintTexture());
		TArray<UMeshComponent*> Committed;
		bool bCalled = false;
		RunPropagatingStroke(Scene, { Scene.Component }, true, Committed, bCalled);

		if (!InOutTest.TestTrue(FString::Printf(TEXT("%s: the action ran"), InBackendName), bCalled))
		{
			// No transaction was recorded, so there is nothing of the stroke to undo.
			return;
		}
		// The brush writes red, green and blue, so the vertex colors keep the alpha the texture started with.
		FImage BeforeLinear;
		Before.CopyTo(BeforeLinear, ERawImageFormat::RGBA32F, EGammaSpace::Linear);
		const uint8 StartAlpha = BeforeLinear.AsRGBA32F()[0].ToFColor(false).A;
		AreAllOverrideColorsNear(InOutTest, *Scene.Component, 0, FColor(255, 0, 0, StartAlpha), 1);

		GEditor->UndoTransaction();
		InOutTest.TestEqual(FString::Printf(TEXT("%s: undo restores the texture"), InBackendName), CountDifferentTexels(Before, GetSourceImage(Scene.Component->GetMeshPaintTexture()), 0), 0);
		const bool bNoColors = !Scene.Component->LODData.IsValidIndex(0) || Scene.Component->LODData[0].OverrideVertexColors == nullptr;
		InOutTest.TestTrue(FString::Printf(TEXT("%s: the same undo removes the vertex colors"), InBackendName), bNoColors);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorPropagationUndoTest, "Editor.MeshPainting.Gpu.VertexColorPropagation.UndoWithStroke", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintVertexColorPropagationUndoTest::RunTest(const FString& Parameters)
{
	// Transactions go to a private buffer, so the undo history of the user running the test is kept.
	const FScopedTestTransactionBuffer Transactions;
	if (!TestTrue(TEXT("The test transactions are kept out of the editor history"), Transactions.IsActive()))
	{
		return false;
	}
	using namespace UE::MeshPaintingGpu::Tests;
	using namespace UE::MeshPaintingGpu::Tests::VertexColorPropagation;

	FScopedBackendChoice BackendChoice;
	BackendChoice.UseGpu(false);
	TestUndoWithStroke(*this, TEXT("CPU"));
	if (!UE::MeshPaintingGpu::CanRunGpuBackend())
	{
		AddInfo(TEXT("The GPU part was skipped, there is no GPU that can run the paint shaders."));
		return true;
	}
	BackendChoice.UseGpu(true);
	TestUndoWithStroke(*this, TEXT("GPU"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintVertexColorPropagationOnlyPaintedTest, "Editor.MeshPainting.Gpu.VertexColorPropagation.OnlyPaintedComponents", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintVertexColorPropagationOnlyPaintedTest::RunTest(const FString& Parameters)
{
	// Transactions go to a private buffer, so the undo history of the user running the test is kept.
	const FScopedTestTransactionBuffer Transactions;
	if (!TestTrue(TEXT("The test transactions are kept out of the editor history"), Transactions.IsActive()))
	{
		return false;
	}
	using namespace UE::MeshPaintingGpu::Tests;
	using namespace UE::MeshPaintingGpu::Tests::VertexColorPropagation;

	FTestPaintScene Painted;
	FTestPaintScene Untouched(FTransform(FVector(10000.0, 0.0, 0.0)));
	if (!TestTrue(TEXT("The scenes are set up"), Painted.IsValid() && Untouched.IsValid()))
	{
		return false;
	}
	TArray<UMeshComponent*> Committed;
	bool bCalled = false;
	RunPropagatingStroke(Painted, { Painted.Component, Untouched.Component }, true, Committed, bCalled);

	TestTrue(TEXT("The action got the painted component only"), Committed.Num() == 1 && Committed[0] == Painted.Component);
	const bool bUntouchedHasNoColors = !Untouched.Component->LODData.IsValidIndex(0) || Untouched.Component->LODData[0].OverrideVertexColors == nullptr;
	TestTrue(TEXT("The component the stroke did not reach keeps its vertex colors"), bUntouchedHasNoColors);

	// A stroke without a dab.
	TArray<UMeshComponent*> NothingCommitted;
	bool bNothingCalled = false;
	RunPropagatingStroke(Untouched, { Untouched.Component }, false, NothingCommitted, bNothingCalled);
	TestFalse(TEXT("A stroke that painted nothing runs no action"), bNothingCalled);
	return true;
}

#endif
