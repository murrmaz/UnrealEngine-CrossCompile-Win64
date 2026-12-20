// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Components/SkeletalMeshComponent.h"
#include "Components/SplineMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "IMeshPaintComponentAdapter.h"
#include "MeshPaintComponentAdapterFactory.h"
#include "MeshPaintCore.h"
#include "MeshPaintGpuUtils.h"
#include "MeshPaintSession.h"
#include "MeshPaintGpuSubsystem.h"
#include "MeshPaintStrokeUtils.h"
#include "MeshPaintTextureAssets.h"
#include "MeshPaintUVAtlas.h"
#include "MeshPaintNaniteFallbackOverride.h"
#include "Materials/Material.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "RenderingThread.h"
#include "StaticMeshResources.h"
#include "Tests/MeshPaintGpuTestUtils.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::MeshPaintingGpu::Tests::AdapterGeometry
{
	/** A transient actor in the editor world holding one skeletal mesh component, destroyed with the scene. */
	struct FSkeletalScene
	{
		explicit FSkeletalScene(USkeletalMesh* InMesh, FVector const& InLocation = FVector::ZeroVector)
		{
			UWorld* World = GEditor->GetEditorWorldContext().World();
			FActorSpawnParameters SpawnParameters;
			SpawnParameters.ObjectFlags = RF_Transient;
			AActor* SpawnedActor = World->SpawnActor<AActor>(InLocation, FRotator::ZeroRotator, SpawnParameters);
			Component = NewObject<USkeletalMeshComponent>(SpawnedActor, NAME_None, RF_Transient);
			SpawnedActor->SetRootComponent(Component);
			Component->SetSkeletalMeshAsset(InMesh);
			Component->RegisterComponent();
			Actor = SpawnedActor;
		}

		~FSkeletalScene()
		{
			if (AActor* SpawnedActor = Actor.Get())
			{
				SpawnedActor->GetWorld()->DestroyActor(SpawnedActor);
			}
		}

		USkeletalMeshComponent* Component = nullptr;
		TWeakObjectPtr<AActor> Actor;
	};

	/**
	 * The engine skeletal cube, with its package dirty flag put back on exit. Painting it calls Modify on the mesh,
	 * and a dirty engine package makes later save-all steps fail, engine content is read-only on build agents.
	 * Declare it before the scene that uses it, so it outlives the scene.
	 */
	struct FScopedSkeletalCube
	{
		FScopedSkeletalCube()
		{
			Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
			bWasDirty = (Mesh != nullptr) && Mesh->GetPackage()->IsDirty();
		}

		~FScopedSkeletalCube()
		{
			if (Mesh != nullptr)
			{
				Mesh->GetPackage()->SetDirtyFlag(bWasDirty);
			}
		}

		USkeletalMesh* Mesh = nullptr;
		bool bWasDirty = false;
	};

	static UStaticMesh* MakeBoxMesh()
	{
		static FTestGeometryStorage Storage;
		return MakeTestStaticMesh(MakeBoxGeometry(Storage));
	}

	static TSharedPtr<FMeshPaintUVAtlas> Bake(UMeshComponent* InComponent)
	{
		UE::MeshPaintingCore::Private::FAdapterCache AdapterCache;
		const TSharedPtr<IMeshPaintComponentAdapter> Adapter = AdapterCache.FindOrCreate(InComponent, 0);
		return Adapter.IsValid() ? UMeshPaintGpuSubsystem::GetChecked().FindOrBakeAtlas(InComponent, *Adapter, 0, FIntPoint(64, 64)) : nullptr;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometrySplineEditTest, "Editor.MeshPainting.Gpu.AdapterGeometry.SplineEditRebakes", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometrySplineEditTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu;
	using namespace UE::MeshPaintingGpu::Tests::AdapterGeometry;

	UMeshPaintGpuSubsystem& Subsystem = UMeshPaintGpuSubsystem::GetChecked();
	Subsystem.ReleaseAll();
	UStaticMesh* Mesh = MakeBoxMesh();
	Tests::FTestPaintScene Scene(Mesh, TConstArrayView<UMaterialInterface*>(), FTransform::Identity, USplineMeshComponent::StaticClass());
	Tests::FTestPaintScene OtherScene(Mesh, TConstArrayView<UMaterialInterface*>(), FTransform(FVector(0.0, 1000.0, 0.0)), USplineMeshComponent::StaticClass());
	if (!TestTrue(TEXT("The spline scenes"), Scene.Component != nullptr && OtherScene.Component != nullptr))
	{
		return false;
	}

	// Two splines of one mesh with different shapes.
	CastChecked<USplineMeshComponent>(OtherScene.Component)->SetEndPosition(FVector(400.0, 200.0, 0.0), true);
	const TSharedPtr<FMeshPaintUVAtlas> Before = Bake(Scene.Component);
	const TSharedPtr<FMeshPaintUVAtlas> Other = Bake(OtherScene.Component);
	TestTrue(TEXT("Both splines bake an atlas"), Before.IsValid() && Other.IsValid());
	TestTrue(TEXT("Two splines of one mesh with different shapes get their own atlases"), Before != Other);

	// The first spline is edited.
	TestTrue(TEXT("The same shape is served from the cache"), Bake(Scene.Component) == Before);
	CastChecked<USplineMeshComponent>(Scene.Component)->SetEndPosition(FVector(400.0, 200.0, 0.0), true);
	const TSharedPtr<FMeshPaintUVAtlas> After = Bake(Scene.Component);
	TestTrue(TEXT("An edited spline bakes a new atlas"), After.IsValid() && After != Before);
	Subsystem.ReleaseAll();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometrySkeletalRebuildTest, "Editor.MeshPainting.Gpu.AdapterGeometry.SkeletalRebuildRebakes", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometrySkeletalRebuildTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu;
	using namespace UE::MeshPaintingGpu::Tests::AdapterGeometry;

	const FScopedSkeletalCube SkeletalCube;
	USkeletalMesh* Mesh = SkeletalCube.Mesh;
	if (!TestNotNull(TEXT("The engine skeletal cube loads"), Mesh))
	{
		return false;
	}
	UMeshPaintGpuSubsystem& Subsystem = UMeshPaintGpuSubsystem::GetChecked();
	Subsystem.ReleaseAll();
	FSkeletalScene Scene(Mesh);
	const int32 StartBakes = Subsystem.GetNumAtlasBakes();
	const TSharedPtr<FMeshPaintUVAtlas> Before = Bake(Scene.Component);
	TestTrue(TEXT("The same mesh is served from the cache"), Before.IsValid() && Bake(Scene.Component) == Before);
	// What a rebuild or reimport of the mesh broadcasts once its render data is cached again.
	Mesh->OnPostMeshCached().Broadcast(Mesh);
	const TSharedPtr<FMeshPaintUVAtlas> After = Bake(Scene.Component);
	TestTrue(TEXT("A rebuilt skeletal mesh bakes a new atlas"), After.IsValid() && After != Before);
	TestEqual(TEXT("Two bakes in all"), Subsystem.GetNumAtlasBakes(), StartBakes + 2);
	Subsystem.ReleaseAll();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometryTriangleRangesTest, "Editor.MeshPainting.Gpu.AdapterGeometry.TriangleRangeLookup", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometryTriangleRangesTest::RunTest(const FString& Parameters)
{
	UE::MeshPaintingCore::FMeshPaintTextureSections Sections;
	Sections.SectionIndices = { 0 };
	Sections.TriangleRanges = { { 0, 2 }, { 5, 1 }, { 9, 3 } };
	TestTrue(TEXT("The first triangle of the first range"), Sections.HasTriangle(0));
	TestTrue(TEXT("The last triangle of the first range"), Sections.HasTriangle(1));
	TestFalse(TEXT("The gap after the first range"), Sections.HasTriangle(2));
	TestFalse(TEXT("The triangle before a range"), Sections.HasTriangle(4));
	TestTrue(TEXT("A range of one triangle"), Sections.HasTriangle(5));
	TestFalse(TEXT("The triangle after a range of one"), Sections.HasTriangle(6));
	TestTrue(TEXT("The last triangle of the last range"), Sections.HasTriangle(11));
	TestFalse(TEXT("Past the last range"), Sections.HasTriangle(12));
	TestFalse(TEXT("Before the first range"), Sections.HasTriangle(-1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometrySkeletalSectionsTest, "Editor.MeshPainting.Gpu.AdapterGeometry.SkeletalSections", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometrySkeletalSectionsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu;
	using namespace UE::MeshPaintingGpu::Tests::AdapterGeometry;

	const FScopedSkeletalCube SkeletalCube;
	USkeletalMesh* Mesh = SkeletalCube.Mesh;
	if (!TestNotNull(TEXT("The engine skeletal cube loads"), Mesh))
	{
		return false;
	}
	FSkeletalScene Scene(Mesh);
	UTexture2D* Sampled = Tests::MakeTestTexture(FIntPoint(4, 4), [](const int32, const int32) { return FColor::White; });
	UTexture2D* NotSampled = Tests::MakeTestTexture(FIntPoint(4, 4), [](const int32, const int32) { return FColor::Black; });
	Tests::FTestTextureSample Sample;
	Sample.Texture = Sampled;
	UMaterial* Material = Tests::MakeTestMaterial({ Sample });
	for (int32 SlotIndex = 0; SlotIndex < Scene.Component->GetNumMaterials(); ++SlotIndex)
	{
		Scene.Component->SetMaterial(SlotIndex, Material);
	}

	UE::MeshPaintingCore::Private::FAdapterCache AdapterCache;
	const TSharedPtr<IMeshPaintComponentAdapter> Adapter = AdapterCache.FindOrCreate(Scene.Component, 0);
	if (!TestTrue(TEXT("The skeletal adapter is made"), Adapter.IsValid()))
	{
		return false;
	}
	const int32 NumTriangles = Adapter->GetMeshIndices().Num() / 3;
	TestTrue(TEXT("Every triangle names a material slot"), NumTriangles > 0 && Adapter->GetTriangleMaterialIndex(0) != INDEX_NONE && Adapter->GetTriangleMaterialIndex(NumTriangles - 1) != INDEX_NONE);

	const UE::MeshPaintingCore::FMeshPaintTextureSections Sections = UE::MeshPaintingCore::FindSectionsSamplingTexture(Scene.Component, Sampled, Adapter.Get());
	int32 NumCovered = 0;
	for (UE::MeshPaintingCore::FMeshPaintTriangleRange const& Range : Sections.TriangleRanges)
	{
		NumCovered += Range.NumTriangles;
	}
	TestEqual(TEXT("A texture every slot samples covers every triangle"), NumCovered, NumTriangles);
	TestTrue(TEXT("It counts as every section"), Sections.bAllSections);
	TestTrue(TEXT("A texture no slot samples has no sections"), UE::MeshPaintingCore::FindSectionsSamplingTexture(Scene.Component, NotSampled, Adapter.Get()).SectionIndices.IsEmpty());
	TestTrue(TEXT("Without an adapter a skeletal mesh has no sections"), UE::MeshPaintingCore::FindSectionsSamplingTexture(Scene.Component, Sampled).SectionIndices.IsEmpty());
	return true;
}

namespace UE::MeshPaintingGpu::Tests::AdapterGeometry
{
	/** A material whose only sample is the texture. */
	static UMaterial* MakeSamplingMaterial(UTexture* InTexture)
	{
		FTestTextureSample Sample;
		Sample.Texture = InTexture;
		return MakeTestMaterial({ Sample });
	}

	/** A big hard dab at each location, so every component near one is reached all over. Returns the number of components painted. */
	static int32 StrokeTextureAsset(TConstArrayView<UMeshComponent*> InComponents, UTexture2D* InTexture, TConstArrayView<FVector> InLocations)
	{
		FMeshPaintTextureTarget Target;
		Target.Texture = InTexture;
		FMeshPaintStroke Stroke(InComponents, Target, MakeHardBrush(300.0f), INVTEXT("Adapter geometry test stroke"));
		for (FVector const& Location : InLocations)
		{
			FMeshPaintDab Dab;
			Dab.Location = Location;
			Dab.Normal = FVector::UpVector;
			Dab.Tangent = FVector::ForwardVector;
			Stroke.ApplyDab(Dab);
		}
		const int32 NumPainted = Stroke.GetPaintedComponents().Num();
		Stroke.End();
		FlushRenderingCommands();
		return NumPainted;
	}

	static UTexture2D* MakeGreyTexture()
	{
		return MakeTestTexture(FIntPoint(64, 64), [](const int32, const int32) { return FColor(128, 128, 128, 255); });
	}

	/** Paints the same stroke on the CPU and on the GPU, each into its own copy of the texture, and compares them. */
	static void TestCpuGpuParity(FAutomationTestBase& InOutTest, const TCHAR* InWhat, UMeshComponent* InComponent, TFunctionRef<void(UTexture*)> InUseTexture)
	{
		UTexture2D* CpuTexture = MakeGreyTexture();
		UTexture2D* GpuTexture = MakeGreyTexture();
		const FImage Start = GetSourceImage(CpuTexture);
		UMeshComponent* Components[] = { InComponent };
		const FVector Locations[] = { InComponent->GetComponentLocation() };

		FScopedBackendChoice BackendChoice;
		BackendChoice.UseGpu(false);
		InUseTexture(CpuTexture);
		StrokeTextureAsset(Components, CpuTexture, Locations);
		BackendChoice.UseGpu(true);
		InUseTexture(GpuTexture);
		StrokeTextureAsset(Components, GpuTexture, Locations);

		const FImage CpuImage = GetSourceImage(CpuTexture);
		InOutTest.TestTrue(*FString::Printf(TEXT("%s: the CPU stroke paints"), InWhat), CountDifferentTexels(Start, CpuImage, 0) > 0);
		InOutTest.TestEqual(*FString::Printf(TEXT("%s: the GPU stroke matches the CPU stroke"), InWhat), CountDifferentTexels(CpuImage, GetSourceImage(GpuTexture), ParityTolerance), 0);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometryGpuOnEachTypeTest, "Editor.MeshPainting.Gpu.AdapterGeometry.TextureAssetGpuOnEachType", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometryGpuOnEachTypeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu;
	using namespace UE::MeshPaintingGpu::Tests::AdapterGeometry;

	if (!CanRunGpuBackend())
	{
		AddInfo(TEXT("Skipped, there is no GPU that can run the paint shaders."));
		return true;
	}
	Tests::FTestPaintScene SplineScene(MakeBoxMesh(), TConstArrayView<UMaterialInterface*>(), FTransform::Identity, USplineMeshComponent::StaticClass());
	const FScopedSkeletalCube SkeletalCube;
	USkeletalMesh* SkeletalMesh = SkeletalCube.Mesh;
	if (!TestTrue(TEXT("The spline scene and the skeletal cube"), SplineScene.Component != nullptr && SkeletalMesh != nullptr))
	{
		return false;
	}
	FSkeletalScene SkeletalScene(SkeletalMesh, FVector(0.0, 2000.0, 0.0));

	TestCpuGpuParity(*this, TEXT("Spline mesh"), SplineScene.Component, [&SplineScene](UTexture* InTexture)
	{
		SplineScene.Component->SetMaterial(0, MakeSamplingMaterial(InTexture));
	});
	TestCpuGpuParity(*this, TEXT("Skeletal mesh"), SkeletalScene.Component, [&SkeletalScene](UTexture* InTexture)
	{
		UMaterial* Material = MakeSamplingMaterial(InTexture);
		for (int32 SlotIndex = 0; SlotIndex < SkeletalScene.Component->GetNumMaterials(); ++SlotIndex)
		{
			SkeletalScene.Component->SetMaterial(SlotIndex, Material);
		}
	});
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometryMixedSelectionTest, "Editor.MeshPainting.Gpu.AdapterGeometry.MixedSelection", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometryMixedSelectionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu;
	using namespace UE::MeshPaintingGpu::Tests::AdapterGeometry;

	UTexture2D* Texture = MakeGreyTexture();
	UMaterial* Material = MakeSamplingMaterial(Texture);
	UStaticMesh* Mesh = MakeBoxMesh();
	UMaterialInterface* Materials[] = { Material };
	Tests::FTestPaintScene StaticScene(Mesh, Materials, FTransform(FVector(0.0, 4000.0, 0.0)));
	Tests::FTestPaintScene SplineScene(Mesh, Materials, FTransform(FVector(0.0, 5000.0, 0.0)), USplineMeshComponent::StaticClass());
	const FScopedSkeletalCube SkeletalCube;
	USkeletalMesh* SkeletalMesh = SkeletalCube.Mesh;
	if (StaticScene.Component == nullptr || SplineScene.Component == nullptr || SkeletalMesh == nullptr)
	{
		AddError(TEXT("The scenes are not made"));
		return false;
	}
	FSkeletalScene SkeletalScene(SkeletalMesh, FVector(0.0, 6000.0, 0.0));
	if (SkeletalScene.Component == nullptr)
	{
		AddError(TEXT("The skeletal scene is not made"));
		return false;
	}
	for (int32 SlotIndex = 0; SlotIndex < SkeletalScene.Component->GetNumMaterials(); ++SlotIndex)
	{
		SkeletalScene.Component->SetMaterial(SlotIndex, Material);
	}

	UMeshComponent* Components[] = { StaticScene.Component, SplineScene.Component, SkeletalScene.Component };
	const FVector Locations[] = { StaticScene.Component->GetComponentLocation(), SplineScene.Component->GetComponentLocation(), SkeletalScene.Component->GetComponentLocation() };
	Tests::FScopedBackendChoice BackendChoice;
	BackendChoice.UseGpu(CanRunGpuBackend());
	TestEqual(TEXT("One stroke paints the static mesh, the spline mesh and the skeletal mesh"), StrokeTextureAsset(Components, Texture, Locations), 3);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometrySplineTextureColorTest, "Editor.MeshPainting.Gpu.AdapterGeometry.SplineTextureColorPreview", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometrySplineTextureColorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu;
	using namespace UE::MeshPaintingGpu::Tests::AdapterGeometry;

	if (!CanRunGpuBackend())
	{
		AddInfo(TEXT("Skipped, there is no GPU that can run the paint shaders."));
		return true;
	}
	Tests::FTestPaintScene Scene(MakeBoxMesh(), TConstArrayView<UMaterialInterface*>(), FTransform::Identity, USplineMeshComponent::StaticClass());
	if (!TestNotNull(TEXT("The spline scene"), Scene.Component))
	{
		return false;
	}
	Scene.Component->SetMeshPaintTexture(MakeGreyTexture());
	Scene.Texture = Scene.Component->GetMeshPaintTexture();

	Tests::FScopedBackendChoice BackendChoice;
	BackendChoice.UseGpu(true);
	UMeshComponent* Components[] = { Scene.Component };
	UE::MeshPaintingCore::FMeshPaintSession Session;
	Session.SetComponents(Components);
	{
		FMeshPaintStroke Stroke(Components, EMeshPaintStrokeTarget::MeshPaintTexture, Tests::MakeHardBrush(300.0f), INVTEXT("Spline texture color test stroke"), &Session);
		FMeshPaintDab Dab;
		Dab.Location = Scene.Component->GetComponentLocation();
		Dab.Normal = FVector::UpVector;
		Dab.Tangent = FVector::ForwardVector;
		Stroke.ApplyDab(Dab);
		Stroke.UpdatePreview();
		FlushRenderingCommands();
		TestTrue(TEXT("During the stroke the GPU working copy holds the paint, so the spline has a live preview"), Scene.CountWorkingTexelsDifferentFromSource() > 0);
		Stroke.End();
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometrySubstituteTest, "Editor.MeshPainting.Gpu.AdapterGeometry.SubstituteGeometry", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometrySubstituteTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu;

	Tests::FTestGeometryStorage Storage;
	const TStrongObjectPtr<UStaticMesh> Mesh(Tests::MakeTestStaticMesh(Tests::MakeFragmentedGeometry(FIntPoint(16, 16), 6.0f, 2.0f, Storage), Tests::ETestMeshBuild::NaniteReducedFallback));
	if (!TestTrue(TEXT("A Nanite test mesh was built"), Mesh.IsValid() && Mesh->IsNaniteEnabled() && Mesh->GetRenderData() != nullptr))
	{
		return false;
	}
	Tests::FTestPaintScene Scene(Mesh.Get(), TConstArrayView<UMaterialInterface*>());
	if (!TestNotNull(TEXT("The scene"), Scene.Component))
	{
		return false;
	}

	UE::MeshPaintingCore::Private::FAdapterCache PlainCache;
	const TSharedPtr<IMeshPaintComponentAdapter> PlainAdapter = PlainCache.FindOrCreate(Scene.Component, 0);
	TestTrue(TEXT("Without the override LOD 0 reads the render mesh"), PlainAdapter.IsValid() && !PlainAdapter->UsesSubstituteGeometry());

	FMeshPaintNaniteFallbackOverride Override;
	Override.SetOverriddenMeshes({ Mesh.Get() });
	UE::MeshPaintingCore::Private::FAdapterCache AdapterCache;
	const TSharedPtr<IMeshPaintComponentAdapter> Adapter = AdapterCache.FindOrCreate(Scene.Component, 0);
	if (!TestTrue(TEXT("The LOD 0 adapter"), Adapter.IsValid()))
	{
		return false;
	}
	// The vertex color backend refuses this adapter, its vertices are not the render vertices.
	TestTrue(TEXT("With the override LOD 0 reads the full detail duplicate"), Adapter->UsesSubstituteGeometry());
	TestTrue(TEXT("Its source is still the mesh the component shows"), Adapter->GetSourceAsset() == Mesh.Get());

	// A spline mesh component of the overridden mesh paints the full detail triangles too.
	UStaticMesh* FullDetail = FMeshPaintNaniteFallbackOverride::FindGeometryMesh(Mesh.Get());
	if (!TestTrue(TEXT("The override built a full detail duplicate"), FullDetail != nullptr && FullDetail != Mesh.Get()))
	{
		return false;
	}
	const int32 FullDetailIndices = FullDetail->GetRenderData()->LODResources[0].IndexBuffer.GetNumIndices();
	const int32 FallbackIndices = Mesh->GetRenderData()->LODResources[0].IndexBuffer.GetNumIndices();
	if (!TestTrue(TEXT("The fallback has fewer triangles than the full detail mesh, so the case is meaningful"), FallbackIndices < FullDetailIndices))
	{
		return false;
	}
	Tests::FTestPaintScene SplineScene(Mesh.Get(), TConstArrayView<UMaterialInterface*>(), FTransform::Identity, USplineMeshComponent::StaticClass());
	if (!TestNotNull(TEXT("The spline scene"), SplineScene.Component))
	{
		return false;
	}
	const TSharedPtr<IMeshPaintComponentAdapter> SplineAdapter = UE::MeshPaintingCore::CreateAdapterForMesh(SplineScene.Component, 0);
	if (!TestTrue(TEXT("The spline adapter is made"), SplineAdapter.IsValid()))
	{
		return false;
	}
	// Sections and the atlas read the full detail mesh, so the adapter's triangles must be the same ones.
	TestEqual(TEXT("The spline adapter paints the full detail triangles"), SplineAdapter->GetMeshIndices().Num(), FullDetailIndices);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintAdapterGeometrySkeletalBadRemapTest, "Editor.MeshPainting.Gpu.AdapterGeometry.SkeletalBadRemap", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMeshPaintAdapterGeometrySkeletalBadRemapTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingGpu;
	using namespace UE::MeshPaintingGpu::Tests::AdapterGeometry;

	const FScopedSkeletalCube SkeletalCube;
	USkeletalMesh* Mesh = SkeletalCube.Mesh;
	FSkeletalMeshLODInfo* LODInfo = (Mesh != nullptr) ? Mesh->GetLODInfo(0) : nullptr;
	FSkeletalMeshRenderData* RenderData = (Mesh != nullptr) ? Mesh->GetResourceForRendering() : nullptr;
	if (LODInfo == nullptr || RenderData == nullptr || RenderData->LODRenderData.Num() == 0 || RenderData->LODRenderData[0].RenderSections.Num() == 0)
	{
		AddError(TEXT("The engine skeletal cube doesn't load with a LOD 0"));
		return false;
	}
	FSkeletalScene Scene(Mesh);

	// A remap to a slot the mesh does not have, which the renderer ignores. Put back on exit, the mesh is the engine one.
	const TArray<int32> SavedMap = LODInfo->LODMaterialMap;
	ON_SCOPE_EXIT
	{
		LODInfo->LODMaterialMap = SavedMap;
	};
	const int32 NumSections = RenderData->LODRenderData[0].RenderSections.Num();
	LODInfo->LODMaterialMap.Init(Mesh->GetMaterials().Num() + 5, NumSections);

	UE::MeshPaintingCore::Private::FAdapterCache AdapterCache;
	const TSharedPtr<IMeshPaintComponentAdapter> Adapter = AdapterCache.FindOrCreate(Scene.Component, 0);
	if (!TestTrue(TEXT("The skeletal adapter is made"), Adapter.IsValid()))
	{
		return false;
	}
	FSkelMeshRenderSection const& Section = RenderData->LODRenderData[0].RenderSections[0];
	TestEqual(TEXT("The section keeps its own slot, as the renderer draws it"), Adapter->GetTriangleMaterialIndex((int32)Section.BaseIndex / 3), (int32)Section.MaterialIndex);
	return true;
}

#endif
