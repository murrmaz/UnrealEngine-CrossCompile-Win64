// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Tools/MetaHumanTargetPreviewBuilder.h"

#include "ConversionUtils/SceneComponentToDynamicMesh.h"
#include "DNA.h"
#include "DNAReader.h"
#include "DynamicMesh/MeshNormals.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "MeshDescriptionToDynamicMesh.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshEditorData.h"

#define LOCTEXT_NAMESPACE "MetaHumanTargetPreviewBuilder"

namespace UE::MetaHuman::TargetPreview
{
bool Capture(UObject* InAsset, FBuildInput& OutInput, FText& OutError)
{
	check(IsInGameThread());
	const FMeshDescription* Description = nullptr;
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(InAsset))
	{
		Description = const_cast<UStaticMesh*>(StaticMesh)->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
		if (Description && StaticMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels() > 0)
		{
			const FMeshBuildSettings& Settings = StaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings;
			OutInput.BuildScale = Settings.BuildScale3D;
			OutInput.bRemoveDegenerates = Settings.bRemoveDegenerates;
			OutInput.NormalTangentFlags = EComputeNTBsFlags::BlendOverlappingNormals;
			OutInput.NormalTangentFlags |= Settings.bRecomputeNormals ? EComputeNTBsFlags::Normals : EComputeNTBsFlags::None;
			OutInput.NormalTangentFlags |= Settings.bRecomputeTangents ? EComputeNTBsFlags::Tangents : EComputeNTBsFlags::None;
			OutInput.NormalTangentFlags |= Settings.bUseMikkTSpace ? EComputeNTBsFlags::UseMikkTSpace : EComputeNTBsFlags::None;
			OutInput.NormalTangentFlags |= Settings.bComputeWeightedNormals ? EComputeNTBsFlags::WeightedNTBs : EComputeNTBsFlags::None;
			OutInput.MaterialMap = Conversion::GetPolygonGroupToMaterialIndexMap(StaticMesh, Conversion::EMeshLODType::SourceModel, 0);
		}
	}
	else if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(InAsset))
	{
		Description = SkeletalMesh->GetMeshDescription(0);
		const FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(0);
		if (Description)
		{
			const FStaticMeshConstAttributes Attributes(*Description);
			const auto SlotNames = Attributes.GetPolygonGroupMaterialSlotNames();
			const TArray<FSkeletalMaterial>& Materials = SkeletalMesh->GetMaterials();
			for (FPolygonGroupID Group : Description->PolygonGroups().GetElementIDs())
			{
				const FName SlotName = SlotNames[Group];
				int32 MaterialIndex = SlotName.IsNone() ? INDEX_NONE : Materials.IndexOfByPredicate(
					[SlotName](const FSkeletalMaterial& Material) { return Material.ImportedMaterialSlotName == SlotName; });
				if (MaterialIndex == INDEX_NONE)
				{
					MaterialIndex = Group.GetValue();
				}
				const int32 SectionIndex = OutInput.MaterialMap.Num();
				if (LODInfo && LODInfo->LODMaterialMap.IsValidIndex(SectionIndex)
					&& Materials.IsValidIndex(LODInfo->LODMaterialMap[SectionIndex]))
				{
					MaterialIndex = LODInfo->LODMaterialMap[SectionIndex];
				}
				OutInput.MaterialMap.Add(Materials.IsValidIndex(MaterialIndex) ? MaterialIndex : 0);
			}
		}
		if (LODInfo)
		{
			const FSkeletalMeshBuildSettings& Settings = LODInfo->BuildSettings;
			OutInput.bRemoveDegenerates = Settings.bRemoveDegenerates;
			OutInput.NormalTangentFlags = EComputeNTBsFlags::BlendOverlappingNormals;
			OutInput.NormalTangentFlags |= Settings.bRecomputeNormals ? EComputeNTBsFlags::Normals : EComputeNTBsFlags::None;
			OutInput.NormalTangentFlags |= Settings.bRecomputeTangents ? EComputeNTBsFlags::Tangents : EComputeNTBsFlags::None;
			OutInput.NormalTangentFlags |= Settings.bUseMikkTSpace ? EComputeNTBsFlags::UseMikkTSpace : EComputeNTBsFlags::None;
			OutInput.NormalTangentFlags |= Settings.bComputeWeightedNormals ? EComputeNTBsFlags::WeightedNTBs : EComputeNTBsFlags::None;
		}
	}
	else if (UDNA* Dna = Cast<UDNA>(InAsset))
	{
		const TSharedPtr<IDNAReader> Reader = Dna->GetDNAReader();
		if (Reader.IsValid() && Reader->GetLODCount() > 0)
		{
			for (uint16 MeshIndex : Reader->GetMeshIndicesForLOD(0))
			{
				if (MeshIndex >= Reader->GetMeshCount()) { continue; }
				FDnaMeshSnapshot& Mesh = OutInput.DnaMeshes.AddDefaulted_GetRef();
				Mesh.bReverseWinding = Reader->GetFaceWindingOrder() == EFaceWindingOrder::CCW;
				const uint32 Count = Reader->GetVertexPositionCount(MeshIndex);
				Mesh.Positions.Reserve(Count);
				for (uint32 Vertex = 0; Vertex < Count; ++Vertex)
				{
					Mesh.Positions.Add(Reader->GetVertexPosition(MeshIndex, Vertex));
				}
				for (uint32 Face = 0; Face < Reader->GetFaceCount(MeshIndex); ++Face)
				{
					TArray<int32>& Indices = Mesh.Faces.AddDefaulted_GetRef();
					for (uint32 Layout : Reader->GetFaceVertexLayoutIndices(MeshIndex, Face))
					{
						Indices.Add(Reader->GetVertexLayout(MeshIndex, Layout).Position);
					}
				}
			}
			if (!OutInput.DnaMeshes.IsEmpty()) { return true; }
		}
	}
	if (Description)
	{
		OutInput.MeshDescription = MakeUnique<FMeshDescription>(*Description);
		return true;
	}
	OutError = LOCTEXT("NoGeometry", "This template has no supported LOD 0 geometry.");
	return false;
}

FBuildResult Build(FBuildInput&& Input, const FThreadSafeBool& Cancelled)
{
	FBuildResult Result;
	auto AddMesh = [&Result](TSharedPtr<FPreparedMesh, ESPMode::ThreadSafe> Mesh)
	{
		if (Mesh->Mesh.TriangleCount() > 0)
		{
			Mesh->Spatial = MakeUnique<Geometry::FDynamicMeshAABBTree3>(&Mesh->Mesh);
			Result.Meshes.Add(MoveTemp(Mesh));
		}
	};
	if (Cancelled) { return Result; }
	if (Input.MeshDescription)
	{
		FMeshDescription& Description = *Input.MeshDescription;
		if (!Input.BuildScale.Equals(FVector::OneVector))
		{
			FTransform Scale = FTransform::Identity;
			Scale.SetScale3D(Input.BuildScale);
			FStaticMeshOperations::ApplyTransform(Description, Scale, true);
		}
		FStaticMeshOperations::ComputeTriangleTangentsAndNormals(Description,
			Input.bRemoveDegenerates ? UE_SMALL_NUMBER : 0.0f);
		FStaticMeshOperations::ComputeTangentsAndNormals(Description, Input.NormalTangentFlags);
		if (Cancelled) { return Result; }
		TSharedPtr<FPreparedMesh, ESPMode::ThreadSafe> Mesh = MakeShared<FPreparedMesh, ESPMode::ThreadSafe>();
		FMeshDescriptionToDynamicMesh Converter;
		Converter.bUseCompactedPolygonGroupIDValues = true;
		Converter.SetPolygonGroupToMaterialIndexMap(Input.MaterialMap);
		Converter.Convert(&Description, Mesh->Mesh, true);
		if (!Cancelled) { AddMesh(MoveTemp(Mesh)); }
	}
	for (const FDnaMeshSnapshot& Source : Input.DnaMeshes)
	{
		if (Cancelled) { return FBuildResult(); }
		TSharedPtr<FPreparedMesh, ESPMode::ThreadSafe> Mesh = MakeShared<FPreparedMesh, ESPMode::ThreadSafe>();
		for (const FVector& Position : Source.Positions) { Mesh->Mesh.AppendVertex(Position); }
		for (const TArray<int32>& Face : Source.Faces)
		{
			if (Cancelled) { return FBuildResult(); }
			for (int32 Corner = 2; Corner < Face.Num(); ++Corner)
			{
				const int32 A = Face[0], B = Face[Corner - 1], C = Face[Corner];
				if (!Source.Positions.IsValidIndex(A) || !Source.Positions.IsValidIndex(B)
					|| !Source.Positions.IsValidIndex(C) || A == B || A == C || B == C) { continue; }
				int32 Triangle = Mesh->Mesh.AppendTriangle(A, Source.bReverseWinding ? C : B, Source.bReverseWinding ? B : C);
				if (Triangle < 0)
				{
					const int32 NewA = Mesh->Mesh.AppendVertex(Source.Positions[A]);
					const int32 NewB = Mesh->Mesh.AppendVertex(Source.Positions[B]);
					const int32 NewC = Mesh->Mesh.AppendVertex(Source.Positions[C]);
					Mesh->Mesh.AppendTriangle(NewA, Source.bReverseWinding ? NewC : NewB, Source.bReverseWinding ? NewB : NewC);
				}
			}
		}
		Mesh->Mesh.EnableAttributes();
		Geometry::FMeshNormals::InitializeOverlayToPerVertexNormals(Mesh->Mesh.Attributes()->PrimaryNormals(), false);
		Geometry::FMeshNormals::QuickRecomputeOverlayNormals(Mesh->Mesh);
		AddMesh(MoveTemp(Mesh));
	}
	if (Result.Meshes.IsEmpty() && !Cancelled)
	{
		Result.Error = LOCTEXT("EmptyGeometry", "The template did not produce any preview triangles.");
	}
	return Result;
}
}

#undef LOCTEXT_NAMESPACE
