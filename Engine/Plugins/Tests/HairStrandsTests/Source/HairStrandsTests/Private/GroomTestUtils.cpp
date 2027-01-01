// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "GroomTestUtils.h"

#include "Animation/Skeleton.h"
#include "BoneWeights.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "GeometryCache.h"
#include "GeometryCacheConstantTopologyWriter.h"
#include "GroomAsset.h"
#include "GroomBindingAsset.h"
#include "GroomBindingCompiler.h"
#include "GroomBuilder.h"
#include "GroomImportOptions.h"
#include "GroomSettings.h"
#include "HairAttributes.h"
#include "HairStrandsEditor.h"
#include "HairStrandsImporter.h"
#include "HairStrandsTranslator.h"
#include "Interfaces/IPluginManager.h"
#include "Logging/LogMacros.h"
#include "MeshDescription.h"
#include "Misc/Guid.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshEditorData.h"
#include "UObject/Package.h"

DEFINE_LOG_CATEGORY_STATIC(LogGroomTests, Log, All);

namespace UE::Groom::Test
{
	static const FName RootBoneName(TEXT("Root"));
	static const FName MaterialSlotName(TEXT("Default"));

	FVector2f MakeDDCSalt()
	{
		const FGuid Guid = FGuid::NewGuid();
		return FVector2f(float(Guid.A & 0xFFFF) / 65536.0f, float(Guid.B & 0xFFFF) / 65536.0f);
	}

	FHairDescription MakeHairDescription(TConstArrayView<int32> CurveVertexCounts, const FVector2f& Offset, float RowSpacingY)
	{
		FHairDescription HairDescription;
		for (int32 CurveIndex = 0; CurveIndex < CurveVertexCounts.Num(); ++CurveIndex)
		{
			const int32 VertexCount = CurveVertexCounts[CurveIndex];
			const FStrandID StrandID = HairDescription.AddStrand();
			SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::VertexCount, VertexCount);
			SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::Width, 0.01f);
			for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex)
			{
				const FVertexID VertexID = HairDescription.AddVertex();
				SetHairVertexAttribute(HairDescription, VertexID, HairAttribute::Vertex::Position, FVector3f(float(CurveIndex) + Offset.X, float(CurveIndex % 2) * RowSpacingY + Offset.Y, float(VertexIndex)));
			}
		}
		return HairDescription;
	}

	FHairDescription MakeAttributeHairDescription(bool bPrecomputedWeights, int32 Side)
	{
		using namespace AttributeGroom;
		check(!bPrecomputedWeights || Side == GridSize);
		FHairDescription HairDescription;
		for (int32 CurveIndex = 0; CurveIndex < Side * Side; ++CurveIndex)
		{
			const int32 X = CurveIndex % Side;
			const int32 Y = CurveIndex / Side;
			const bool bGuide = CurveIndex % GuideStep == 0;
			const FStrandID StrandID = HairDescription.AddStrand();
			SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::VertexCount, NumVertices);
			SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::Width, 0.01f + 0.001f * float(X));
			SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::ID, CurveIndex);
			SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::Guide, bGuide ? 1 : 0);
			SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::ClumpID, CurveIndex / 8);
			SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::RootUV, FVector2f(float(X) / Side, float(Y) / Side));
			if (bPrecomputedWeights)
			{
				int32 Guide0 = 0;
				int32 Guide1 = 0;
				float Weight1 = 0.0f;
				GetAuthoredGuides(CurveIndex, Guide0, Guide1, Weight1);
				SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::ClosestGuides, FVector3f(float(Guide0), float(Guide1), float(Guide0)));
				SetHairStrandAttribute(HairDescription, StrandID, HairAttribute::Strand::GuideWeights, FVector3f(1.0f - Weight1, Weight1, 0.0f));
			}
			for (int32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
			{
				const float T = float(VertexIndex) / (NumVertices - 1);
				const FVertexID VertexID = HairDescription.AddVertex();
				SetHairVertexAttribute(HairDescription, VertexID, HairAttribute::Vertex::Position, FVector3f(float(X) + 0.5f * T * T, float(Y) + 0.25f * FMath::Sin(T * float(X)), 4.0f * T));
				SetHairVertexAttribute(HairDescription, VertexID, HairAttribute::Vertex::Color, FVector3f(T, float(X) / Side, float(Y) / Side));
				SetHairVertexAttribute(HairDescription, VertexID, HairAttribute::Vertex::Roughness, 0.25f + 0.5f * T);
				SetHairVertexAttribute(HairDescription, VertexID, HairAttribute::Vertex::AO, 1.0f - 0.5f * T);
			}
		}
		return HairDescription;
	}

	UGroomAsset* CreateGroomAsset(FHairDescription&& HairDescription, const TFunction<void(UGroomAsset&)>& Configure, UObject* Outer, EObjectFlags Flags)
	{
		FHairDescriptionGroups Groups;
		FGroomBuilder::BuildHairDescriptionGroups(HairDescription, Groups);

		UGroomImportOptions* ImportOptions = NewObject<UGroomImportOptions>(GetTransientPackage());
		ImportOptions->InterpolationSettings.SetNum(FMath::Max(1, Groups.HairGroups.Num()));

		UObject* Parent = Outer ? Outer : GetTransientPackage();
		const FHairImportContext ImportContext(ImportOptions, Parent, UGroomAsset::StaticClass(), MakeUniqueObjectName(Parent, UGroomAsset::StaticClass()), Flags);
		UGroomAsset* Groom = FHairStrandsImporter::ImportHair(ImportContext, HairDescription);
		if (Groom && Configure)
		{
			Configure(*Groom);
			if (!Groom->CacheDerivedDatas())
			{
				Groom->ClearFlags(RF_Standalone);
				return nullptr;
			}
		}
		return Groom;
	}

	FString GetTestDataDir()
	{
		return IPluginManager::Get().FindPlugin(TEXT("HairStrandsTests"))->GetBaseDir() / TEXT("Source/HairStrandsTests/TestData");
	}

	FHairDescription LoadTestAbc(const TCHAR* FileName, float Scale)
	{
		const FString Path = GetTestDataDir() / TEXT("Abc") / FileName;
		FGroomConversionSettings Conversion;
		Conversion.Scale = FVector(Scale);
		FHairDescription HairDescription;
		for (const TSharedPtr<IGroomTranslator>& Translator : FGroomEditor::Get().GetHairTranslators())
		{
			if (Translator->CanTranslate(Path))
			{
				if (!Translator->Translate(Path, HairDescription, Conversion))
				{
					UE_LOGF(LogGroomTests, Error, "Failed to translate %ls", *Path);
					return FHairDescription();
				}
				return HairDescription;
			}
		}
		// Logged as an error so the running test fails with the cause, not later on an empty groom
		UE_LOGF(LogGroomTests, Error, "No groom translator for %ls (is the AlembicHairImporter plugin enabled?)", *Path);
		return HairDescription;
	}

	/** Resolution x Resolution quads (see FTestGridMesh), fully weighted to the root bone. */
	static FMeshDescription MakeGridMeshDescription(int32 Resolution, const FTestGridMesh& Grid)
	{
		FRandomStream Random(0x6c8e9cf5);
		const float CellSize = 2.0f * Grid.Extent / Resolution;
		FMeshDescription MeshDescription;
		FSkeletalMeshAttributes Attributes(MeshDescription);
		Attributes.Register();

		const FBoneID BoneID = Attributes.CreateBone();
		Attributes.GetBoneNames().Set(BoneID, RootBoneName);
		Attributes.GetBoneParentIndices().Set(BoneID, INDEX_NONE);
		Attributes.GetBonePoses().Set(BoneID, FTransform::Identity);

		const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
		Attributes.GetPolygonGroupMaterialSlotNames().Set(PolygonGroupID, MaterialSlotName);

		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> BinormalSigns = Attributes.GetVertexInstanceBinormalSigns();

		const int32 RowVertexCount = Resolution + 1;
		TArray<FVertexInstanceID> VertexInstances;
		VertexInstances.Reserve(RowVertexCount * RowVertexCount);
		for (int32 Y = 0; Y < RowVertexCount; ++Y)
		{
			for (int32 X = 0; X < RowVertexCount; ++X)
			{
				const FVector2f UV(float(X) / Resolution, float(Y) / Resolution);
				const FVertexID VertexID = MeshDescription.CreateVertex();
				// Separate statements: argument evaluation order is unspecified
				const float NoiseX = Random.FRandRange(-1.0f, 1.0f);
				const float NoiseY = Random.FRandRange(-1.0f, 1.0f);
				const FVector2f Noise(NoiseX, NoiseY);
				const FVector2f P = (UV * 2.0f - 1.0f) * Grid.Extent + Noise * (Grid.Jitter * CellSize);
				const float K = Grid.Curvature / Grid.Extent;
				Positions[VertexID] = FVector3f(P.X + Grid.Offset.X, P.Y + Grid.Offset.Y, K * P.SizeSquared());

				// Analytic frame of z = K * (x^2 + y^2): normal (-2Kx, -2Ky, 1), tangent along +X (1, 0, 2Kx)
				const FVertexInstanceID InstanceID = MeshDescription.CreateVertexInstance(VertexID);
				UVs.Set(InstanceID, 0, UV);
				Normals[InstanceID] = FVector3f(-2.0f * K * P.X, -2.0f * K * P.Y, 1.0f).GetSafeNormal();
				Tangents[InstanceID] = FVector3f(1.0f, 0.0f, 2.0f * K * P.X).GetSafeNormal();
				BinormalSigns[InstanceID] = 1.0f;
				VertexInstances.Add(InstanceID);
			}
		}

		for (int32 Y = 0; Y < Resolution; ++Y)
		{
			for (int32 X = 0; X < Resolution; ++X)
			{
				const FVertexInstanceID I00 = VertexInstances[Y * RowVertexCount + X];
				const FVertexInstanceID I10 = VertexInstances[Y * RowVertexCount + X + 1];
				const FVertexInstanceID I01 = VertexInstances[(Y + 1) * RowVertexCount + X];
				const FVertexInstanceID I11 = VertexInstances[(Y + 1) * RowVertexCount + X + 1];
				MeshDescription.CreateTriangle(PolygonGroupID, { I00, I11, I10 });
				MeshDescription.CreateTriangle(PolygonGroupID, { I00, I01, I11 });
			}
		}

		FSkinWeightsVertexAttributesRef SkinWeights = Attributes.GetVertexSkinWeights();
		const UE::AnimationCore::FBoneWeight RootWeight(0, 1.0f);
		for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
		{
			SkinWeights.Set(VertexID, MakeArrayView(&RootWeight, 1));
		}

		return MeshDescription;
	}

	USkeletalMesh* CreateSkeletalMesh(int32 NumLODs, const FTestGridMesh& Grid)
	{
		check(NumLODs > 0);

		FReferenceSkeleton RefSkeleton;
		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
		{
			FReferenceSkeletonModifier Modifier(Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
		}
		{
			FReferenceSkeletonModifier Modifier(RefSkeleton, Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
		}

		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		Mesh->PreEditChange(nullptr);
		Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
		Mesh->SetRefSkeleton(RefSkeleton);
		Mesh->CalculateInvRefMatrices();

		FSkeletalMaterial Material;
		Material.MaterialSlotName = MaterialSlotName;
		Material.ImportedMaterialSlotName = MaterialSlotName;
		Mesh->SetMaterials({ Material });

		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			FSkeletalMeshLODInfo& LODInfo = Mesh->AddLODInfo();
			LODInfo.BuildSettings.bRecomputeNormals = false;
			LODInfo.BuildSettings.bRecomputeTangents = false;
			Mesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel());
			Mesh->CreateMeshDescription(LODIndex, MakeGridMeshDescription(FMath::Max(1, 8 >> LODIndex), Grid));
			Mesh->CommitMeshDescription(LODIndex);
		}

		Mesh->PostEditChange();
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
		return Mesh;
	}

	UStaticMesh* CreateStaticMesh(const FVector2f& Offset)
	{
		UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		Mesh->GetStaticMaterials().Add(FStaticMaterial(nullptr, MaterialSlotName, MaterialSlotName));
		FTestGridMesh Grid;
		Grid.Offset = Offset;
		Grid.Extent = 4.0f;
		const FMeshDescription MeshDescription = MakeGridMeshDescription(2, Grid);
		Mesh->BuildFromMeshDescriptions({ &MeshDescription });
		return Mesh;
	}

	UGeometryCache* CreateGeometryCache(int32 NumTracks, const FVector2f& Offset)
	{
		using namespace UE::GeometryCacheHelpers;

		const UStaticMesh* Mesh = CreateStaticMesh(Offset);
		const FMeshDescription* MeshDescription = Mesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
		if (!MeshDescription)
		{
			return nullptr;
		}
		const FStaticMeshConstAttributes Attributes(*MeshDescription);
		const TVertexAttributesConstRef<FVector3f> Positions = Attributes.GetVertexPositions();
		const TVertexInstanceAttributesConstRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();

		UGeometryCache* Cache = NewObject<UGeometryCache>(GetTransientPackage(), NAME_None, RF_Transient);
		FGeometryCacheConstantTopologyWriter Writer(*Cache);
		for (int32 TrackIndex = 0; TrackIndex < NumTracks; ++TrackIndex)
		{
			const int32 WriterIndex = AddTrackWriterFromStaticMesh(Writer, *Mesh);
			if (WriterIndex == INDEX_NONE)
			{
				return nullptr;
			}
			// The writer takes UVs from FDynamicMesh3 vertices, which the converter leaves at zero (UVs live in overlays): retarget needs real ones.
			// The grid has one instance per vertex.
			FGeometryCacheConstantTopologyWriter::FTrackWriter& TrackWriter = Writer.GetTrackWriter(WriterIndex);
			// Indices come from the dynamic mesh, positions from the description: they must share vertex numbering
			if (TrackWriter.ImportedVertexNumbers.Num() != MeshDescription->Vertices().Num())
			{
				return nullptr;
			}
			TArray<TArray<FVector3f>> Frames;
			TArray<FVector3f>& Frame = Frames.AddDefaulted_GetRef();
			Frame.Reserve(MeshDescription->Vertices().Num());
			TrackWriter.UVs.Reset(MeshDescription->Vertices().Num());
			for (const FVertexID VertexID : MeshDescription->Vertices().GetElementIDs())
			{
				Frame.Add(Positions[VertexID]);
				TrackWriter.UVs.Add(UVs.Get(MeshDescription->GetVertexVertexInstanceIDs(VertexID)[0], 0));
			}
			if (!TrackWriter.WriteAndClose(Frames))
			{
				return nullptr;
			}
		}
		return Cache;
	}

	UGroomBindingAsset* CreateBinding(UGroomAsset* Groom, USkeletalMesh* TargetMesh)
	{
		UGroomBindingAsset* Binding = NewObject<UGroomBindingAsset>(GetTransientPackage(), NAME_None, RF_Transient);
		Binding->SetGroomBindingType(EGroomBindingMeshType::SkeletalMesh);
		Binding->SetGroom(Groom);
		Binding->SetTargetSkeletalMesh(TargetMesh);
		return Binding;
	}

	EBuildOutcome BuildBinding(UGroomBindingAsset* Binding, bool* bOutWasCompiling)
	{
		// Shared so a late completion (e.g. deferred on pending dependencies) never writes to a dead stack slot
		TSharedRef<EBuildOutcome> Outcome = MakeShared<EBuildOutcome>(EBuildOutcome::NotCompleted);
		Binding->Build(FOnGroomBindingAssetBuildCompleteNative::CreateLambda([Outcome](UGroomBindingAsset*, EGroomBindingAssetBuildResult InResult)
		{
			*Outcome = InResult == EGroomBindingAssetBuildResult::Succeeded ? EBuildOutcome::Succeeded : EBuildOutcome::Failed;
		}));
		if (bOutWasCompiling)
		{
			*bOutWasCompiling = Binding->IsCompiling();
		}
		FGroomBindingCompilingManager::Get().FinishCompilation({ Binding });
		return *Outcome;
	}
}

#endif // WITH_DEV_AUTOMATION_TESTS
