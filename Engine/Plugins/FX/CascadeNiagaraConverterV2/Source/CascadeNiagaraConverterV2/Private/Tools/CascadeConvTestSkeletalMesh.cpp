// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Tools/CascadeConvTestSkeletalMesh.h"

#include "Animation/Skeleton.h"
#include "BoneWeights.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "MeshDescription.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"
#include "UObject/Package.h"

namespace CascadeConvTestSkeletalMeshPrivate
{
	const FName RootBoneName(TEXT("CascadeConvTestRoot"));
	const FName MaterialSlotName(TEXT("CascadeConvTestMaterial"));

	// Distinct, non-trivial local transforms so a converted offset that ignores bone rotation or position shows up.
	FTransform BonePose(int32 Index)
	{
		return FTransform(FRotator(0.0, 30.0 * (Index + 1), 0.0), FVector(20.0 * (Index + 1), 7.0 * (Index + 1), 13.0 * (Index + 1)));
	}

	FMeshDescription MakeGrid(TConstArrayView<FName> Bones, TConstArrayView<FTransform> Poses)
	{
		FMeshDescription MeshDescription;
		FSkeletalMeshAttributes Attributes(MeshDescription);
		Attributes.Register();

		for (int32 Index = 0; Index < Bones.Num(); ++Index)
		{
			const FBoneID BoneID = Attributes.CreateBone();
			Attributes.GetBoneNames().Set(BoneID, Bones[Index]);
			Attributes.GetBoneParentIndices().Set(BoneID, Index == 0 ? INDEX_NONE : 0);
			Attributes.GetBonePoses().Set(BoneID, Poses[Index]);
		}

		const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
		Attributes.GetPolygonGroupMaterialSlotNames().Set(PolygonGroupID, MaterialSlotName);

		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> BinormalSigns = Attributes.GetVertexInstanceBinormalSigns();

		const int32 Resolution = 2;
		const float Extent = 50.0f;
		TArray<FVertexInstanceID> Instances;
		for (int32 Y = 0; Y <= Resolution; ++Y)
		{
			for (int32 X = 0; X <= Resolution; ++X)
			{
				const FVector2f UV(float(X) / Resolution, float(Y) / Resolution);
				const FVertexID VertexID = MeshDescription.CreateVertex();
				Positions[VertexID] = FVector3f((UV.X * 2.0f - 1.0f) * Extent, (UV.Y * 2.0f - 1.0f) * Extent, 0.0f);
				const FVertexInstanceID InstanceID = MeshDescription.CreateVertexInstance(VertexID);
				UVs.Set(InstanceID, 0, UV);
				Normals[InstanceID] = FVector3f(0.0f, 0.0f, 1.0f);
				Tangents[InstanceID] = FVector3f(1.0f, 0.0f, 0.0f);
				BinormalSigns[InstanceID] = 1.0f;
				Instances.Add(InstanceID);
			}
		}
		const int32 Row = Resolution + 1;
		for (int32 Y = 0; Y < Resolution; ++Y)
		{
			for (int32 X = 0; X < Resolution; ++X)
			{
				const FVertexInstanceID I00 = Instances[Y * Row + X];
				const FVertexInstanceID I10 = Instances[Y * Row + X + 1];
				const FVertexInstanceID I01 = Instances[(Y + 1) * Row + X];
				const FVertexInstanceID I11 = Instances[(Y + 1) * Row + X + 1];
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
}

USkeletalMesh* CascadeConvTestSkeletalMesh::Create(TConstArrayView<FName> BoneNames, TConstArrayView<FName> SocketNames)
{
	using namespace CascadeConvTestSkeletalMeshPrivate;

	TArray<FName> Bones = { RootBoneName };
	TArray<FTransform> Poses = { FTransform::Identity };
	for (const FName& BoneName : BoneNames)
	{
		if (!BoneName.IsNone() && !Bones.Contains(BoneName))
		{
			Poses.Add(BonePose(Bones.Num() - 1));
			Bones.Add(BoneName);
		}
	}

	USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
	FReferenceSkeleton RefSkeleton;
	{
		FReferenceSkeletonModifier SkeletonModifier(Skeleton);
		FReferenceSkeletonModifier MeshModifier(RefSkeleton, Skeleton);
		for (int32 Index = 0; Index < Bones.Num(); ++Index)
		{
			const FMeshBoneInfo Info(Bones[Index], Bones[Index].ToString(), Index == 0 ? INDEX_NONE : 0);
			SkeletonModifier.Add(Info, Poses[Index]);
			MeshModifier.Add(Info, Poses[Index]);
		}
	}

	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	Mesh->PreEditChange(nullptr);
	FSkeletalMeshEngineData& MeshEngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
	MeshEngineData.SetSkeleton(Skeleton);
	Mesh->SetRefSkeleton(RefSkeleton);
	Mesh->CalculateInvRefMatrices();

	FSkeletalMaterial Material;
	Material.MaterialSlotName = MaterialSlotName;
	Material.ImportedMaterialSlotName = MaterialSlotName;
	Mesh->SetMaterials({ Material });

	FSkeletalMeshLODInfo& LODInfo = Mesh->AddLODInfo();
	LODInfo.BuildSettings.bRecomputeNormals = false;
	LODInfo.BuildSettings.bRecomputeTangents = false;
	LODInfo.bAllowCPUAccess = true;
	Mesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel());
	Mesh->CreateMeshDescription(0, MakeGrid(Bones, Poses));
	Mesh->CommitMeshDescription(0);
	Mesh->PostEditChange();
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });

	// Sockets cycle over the bones with their own relative transform, so socket placement differs from bone placement.
	for (int32 Index = 0; Index < SocketNames.Num(); ++Index)
	{
		if (SocketNames[Index].IsNone())
		{
			continue;
		}
		USkeletalMeshSocket* Socket = NewObject<USkeletalMeshSocket>(Mesh);
		Socket->SocketName = SocketNames[Index];
		Socket->BoneName = Bones[Index % Bones.Num()];
		Socket->RelativeLocation = FVector(5.0 * (Index + 1), -3.0 * (Index + 1), 8.0);
		Socket->RelativeRotation = FRotator(0.0, -45.0 * (Index + 1), 0.0);
		MeshEngineData.GetMeshOnlySocketList().Add(Socket);
	}
	MeshEngineData.RebuildSocketMap();
	return Mesh;
}
