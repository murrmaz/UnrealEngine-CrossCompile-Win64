// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ReRootSkeletalMeshDataflowNode.h"

#include "AnimationRuntime.h"
#include "Engine/SkeletalMesh.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletonDataflowUtils.h"
#include "UObject/Package.h"

FReRootSkeletalMeshDataflowNode::FReRootSkeletalMeshDataflowNode(const UE::Dataflow::FNodeParameters& InParam, FGuid InGuid)
	: FDataflowNode(InParam, InGuid)
{
	RegisterInputConnection(&SkeletalMesh);
	RegisterOutputConnection(&SkeletalMesh, &SkeletalMesh);
}

void FReRootSkeletalMeshDataflowNode::Evaluate(UE::Dataflow::FContext& Context, const FDataflowOutput* Out) const
{
	if (!Out->IsA(&SkeletalMesh))
	{
		return;
	}

	const TObjectPtr<USkeletalMesh>& In = GetValue(Context, &SkeletalMesh);

	auto EmitNull = [this, &Context]()
	{
		TObjectPtr<USkeletalMesh> Empty = nullptr;
		SetValue(Context, MoveTemp(Empty), &SkeletalMesh);
	};

	if (!In)
	{
		Context.Warning(TEXT("ReRootSkeletalMesh: Skeletal Mesh is null - emitting null."), this, Out);
		EmitNull();
		return;
	}

	const FReferenceSkeleton& OldRef = In->GetRefSkeleton();
	const TArray<FMeshBoneInfo>& OldInfo = OldRef.GetRawRefBoneInfo();
	const int32 N = OldRef.GetRawBoneNum();
	if (N == 0)
	{
		Context.Warning(TEXT("ReRootSkeletalMesh: Skeletal Mesh has 0 bones - emitting null."), this, Out);
		EmitNull();
		return;
	}

	TArray<FTransform> OldComp;
	FAnimationRuntime::FillUpComponentSpaceTransforms(OldRef, OldRef.GetRawRefBonePose(), OldComp);

	// Centroid of all bones.
	FVector Centroid = FVector::ZeroVector;
	for (const FTransform& T : OldComp)
	{
		Centroid += T.GetLocation();
	}
	Centroid /= static_cast<double>(N);

	// Bone closest to the centroid becomes the new root.
	int32 NewRootIdx = DataflowSkeletonNodes::FindNearestBone(Centroid, OldComp);
	if (NewRootIdx == INDEX_NONE)
	{
		NewRootIdx = 0;
	}

	Context.Info(FString::Printf(TEXT("ReRootSkeletalMesh: centroid=(%.2f, %.2f, %.2f); new root = '%s' (old idx %d)."),
		Centroid.X, Centroid.Y, Centroid.Z,
		*OldInfo[NewRootIdx].Name.ToString(), NewRootIdx), this, Out);

	// Already rooted at the right bone? Pass through a duplicate.
	if (NewRootIdx == 0 && OldInfo[0].ParentIndex == INDEX_NONE)
	{
		USkeletalMesh* Copy = DuplicateObject<USkeletalMesh>(In.Get(), GetTransientPackage());
		TObjectPtr<USkeletalMesh> Result = Copy;
		SetValue(Context, MoveTemp(Result), &SkeletalMesh);
		return;
	}

	// Undirected adjacency from parent-child edges.
	TArray<TArray<int32>> Adj;
	Adj.SetNum(N);
	for (int32 i = 0; i < N; ++i)
	{
		const int32 P = OldInfo[i].ParentIndex;
		if (P == INDEX_NONE)
		{
			continue;
		}
		Adj[i].Add(P);
		Adj[P].Add(i);
	}

	// BFS from the new root; when it runs out, restart from any unmapped bone, so each
	// disconnected part becomes its own root in the new tree.
	TArray<int32> OldToNew;
	OldToNew.Init(INDEX_NONE, N);
	TArray<int32> NewToOld;
	NewToOld.Reserve(N);
	TArray<int32> BFSParentOld;  // parent's OLD idx per new index, INDEX_NONE for roots
	BFSParentOld.Reserve(N);

	auto SeedRoot = [&OldToNew, &NewToOld, &BFSParentOld](int32 OldIdx)
	{
		OldToNew[OldIdx] = NewToOld.Num();
		NewToOld.Add(OldIdx);
		BFSParentOld.Add(INDEX_NONE);
	};

	SeedRoot(NewRootIdx);
	int32 QueueIdx = 0;
	while (true)
	{
		while (QueueIdx < NewToOld.Num())
		{
			const int32 Cur = NewToOld[QueueIdx];
			for (const int32 Nb : Adj[Cur])
			{
				if (OldToNew[Nb] != INDEX_NONE)
				{
					continue;
				}
				OldToNew[Nb] = NewToOld.Num();
				NewToOld.Add(Nb);
				BFSParentOld.Add(Cur);
			}
			++QueueIdx;
		}
		int32 NextRoot = INDEX_NONE;
		for (int32 i = 0; i < N; ++i)
		{
			if (OldToNew[i] == INDEX_NONE)
			{
				NextRoot = i;
				break;
			}
		}
		if (NextRoot == INDEX_NONE)
		{
			break;
		}
		SeedRoot(NextRoot);
	}

	const int32 NumExtraRoots = [&BFSParentOld, &N]()
	{
		int32 Count = 0;
		for (int32 i = 1; i < N; ++i)
		{
			if (BFSParentOld[i] == INDEX_NONE)
			{
				++Count;
			}
		}
		return Count;
	}();
	if (NumExtraRoots > 0)
	{
		Context.Warning(FString::Printf(TEXT("ReRootSkeletalMesh: %d bones disconnected from new root - preserved as additional roots."),
			NumExtraRoots), this, Out);
	}

	// Build new ref-skeleton in BFS order. Parent < child invariant holds because
	// BFS visits parents before children.
	FReferenceSkeleton NewRef;
	{
		// Hand the modifier the source skeleton so it puts the input's virtual bones back,
		// a null one here would quietly drop them.
		FReferenceSkeletonModifier Mod(NewRef, In->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
		for (int32 NewIdx = 0; NewIdx < N; ++NewIdx)
		{
			const int32 OldIdx       = NewToOld[NewIdx];
			const int32 ParentOldIdx = BFSParentOld[NewIdx];
			const int32 ParentNewIdx = (ParentOldIdx == INDEX_NONE) ? INDEX_NONE : OldToNew[ParentOldIdx];

			const FTransform ChildWorld  = OldComp[OldIdx];
			const FTransform ParentWorld = (ParentOldIdx == INDEX_NONE)
				? FTransform::Identity : OldComp[ParentOldIdx];
			const FTransform NewLocal    = ChildWorld.GetRelativeTransform(ParentWorld);

			FMeshBoneInfo NewInfo;
			NewInfo.Name        = OldInfo[OldIdx].Name;
			NewInfo.ExportName  = OldInfo[OldIdx].ExportName;
			NewInfo.ParentIndex = ParentNewIdx;
			Mod.Add(NewInfo, NewLocal, /*bAllowMultipleRoots=*/true);
		}
	}

	// Duplicate input mesh, remap per-LOD bone-index arrays, swap ref-skeleton.
	USkeletalMesh* Copy = DuplicateObject<USkeletalMesh>(In.Get(), GetTransientPackage());
	if (!Copy)
	{
		Context.Warning(TEXT("ReRootSkeletalMesh: DuplicateObject failed."), this, Out);
		EmitNull();
		return;
	}

#if WITH_EDITORONLY_DATA
	if (FSkeletalMeshModel* Model = Copy->GetImportedModel())
	{
		for (FSkeletalMeshLODModel& LOD : Model->LODModels)
		{
			for (FSkelMeshSection& Sec : LOD.Sections)
			{
				for (FBoneIndexType& B : Sec.BoneMap)
				{
					B = static_cast<FBoneIndexType>(OldToNew[B]);
				}
			}

			TArray<FBoneIndexType> NewRequired;
			NewRequired.Reserve(LOD.RequiredBones.Num());
			for (const FBoneIndexType B : LOD.RequiredBones)
			{
				NewRequired.AddUnique(static_cast<FBoneIndexType>(OldToNew[B]));
			}
			// Reparenting can move a bone under an ancestor that was not in the list before,
			// so make sure we pull in the parents the new hierarchy needs.
			NewRef.EnsureParentsExistAndSort(NewRequired);
			LOD.RequiredBones = MoveTemp(NewRequired);

			TArray<FBoneIndexType> NewActive;
			NewActive.Reserve(LOD.ActiveBoneIndices.Num());
			for (const FBoneIndexType B : LOD.ActiveBoneIndices)
			{
				NewActive.AddUnique(static_cast<FBoneIndexType>(OldToNew[B]));
			}
			NewRef.EnsureParentsExistAndSort(NewActive);
			LOD.ActiveBoneIndices = MoveTemp(NewActive);
		}
	}
#endif

	// The render data carries its own copy of the bone indices and nothing downstream
	// re-derives it from the imported model, so remap it the same way.
	if (FSkeletalMeshRenderData* RenderData = Copy->GetResourceForRendering())
	{
		RenderData->RemapBoneMaps([&OldToNew](FBoneIndexType Bone)
		{
			return static_cast<FBoneIndexType>(OldToNew[Bone]);
		});

		for (FSkeletalMeshLODRenderData& LOD : RenderData->LODRenderData)
		{
			TArray<FBoneIndexType> NewRequired;
			NewRequired.Reserve(LOD.RequiredBones.Num());
			for (const FBoneIndexType B : LOD.RequiredBones)
			{
				NewRequired.AddUnique(static_cast<FBoneIndexType>(OldToNew[B]));
			}
			NewRef.EnsureParentsExistAndSort(NewRequired);
			LOD.RequiredBones = MoveTemp(NewRequired);

			TArray<FBoneIndexType> NewActive;
			NewActive.Reserve(LOD.ActiveBoneIndices.Num());
			for (const FBoneIndexType B : LOD.ActiveBoneIndices)
			{
				NewActive.AddUnique(static_cast<FBoneIndexType>(OldToNew[B]));
			}
			NewRef.EnsureParentsExistAndSort(NewActive);
			LOD.ActiveBoneIndices = MoveTemp(NewActive);
		}
	}

	Copy->SetRefSkeleton(NewRef);
	Copy->GetRefBasesInvMatrix().Empty();
	Copy->CalculateInvRefMatrices();

	Context.Info(FString::Printf(TEXT("ReRootSkeletalMesh: re-rooted %d bones; new root = '%s'."),
		N, *OldInfo[NewRootIdx].Name.ToString()), this, Out);

	TObjectPtr<USkeletalMesh> Result = Copy;
	SetValue(Context, MoveTemp(Result), &SkeletalMesh);
}
