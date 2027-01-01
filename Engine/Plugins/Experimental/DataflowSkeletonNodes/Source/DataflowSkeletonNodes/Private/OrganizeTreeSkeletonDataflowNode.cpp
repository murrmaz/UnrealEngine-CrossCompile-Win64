// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "OrganizeTreeSkeletonDataflowNode.h"

#include "AnimationRuntime.h"
#include "Engine/SkeletalMesh.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletonDataflowUtils.h"
#include "UObject/Package.h"

FOrganizeTreeSkeletonDataflowNode::FOrganizeTreeSkeletonDataflowNode(const UE::Dataflow::FNodeParameters& InParam, FGuid InGuid)
	: FDataflowNode(InParam, InGuid)
{
	RegisterInputConnection(&SkeletalMesh);
	RegisterInputConnection(&RootBoneName);
	RegisterOutputConnection(&SkeletalMesh, &SkeletalMesh);
}

void FOrganizeTreeSkeletonDataflowNode::Evaluate(UE::Dataflow::FContext& Context, const FDataflowOutput* Out) const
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
		Context.Warning(TEXT("OrganizeTreeSkeleton: Skeletal Mesh is null - emitting null."), this, Out);
		EmitNull();
		return;
	}

	const FReferenceSkeleton&    OldRef  = In->GetRefSkeleton();
	const TArray<FMeshBoneInfo>& OldInfo = OldRef.GetRawRefBoneInfo();
	const int32 N = OldRef.GetRawBoneNum();
	if (N == 0)
	{
		Context.Warning(TEXT("OrganizeTreeSkeleton: Skeletal Mesh has 0 bones - emitting null."), this, Out);
		EmitNull();
		return;
	}

	TArray<FTransform> OldComp;
	FAnimationRuntime::FillUpComponentSpaceTransforms(OldRef, OldRef.GetRawRefBonePose(), OldComp);

	// Pick the root.
	const FName RootName = GetValue(Context, &RootBoneName);
	int32 RootOld = INDEX_NONE;
	if (RootName != NAME_None)
	{
		// FindBoneIndex searches the final bones, so it can hand back a virtual bone,
		// and we only ever index the raw ones here.
		RootOld = OldRef.FindBoneIndex(RootName);
		if (RootOld >= N)
		{
			Context.Warning(FString::Printf(TEXT("OrganizeTreeSkeleton: RootBoneName '%s' is a virtual bone, which cannot be used as a root - falling back to min-Z."),
				*RootName.ToString()), this, Out);
			RootOld = INDEX_NONE;
		}
		else if (RootOld == INDEX_NONE)
		{
			Context.Warning(FString::Printf(TEXT("OrganizeTreeSkeleton: RootBoneName '%s' not found in source skeleton - falling back to min-Z."),
				*RootName.ToString()), this, Out);
		}
	}
	if (RootOld == INDEX_NONE)
	{
		double MinZ = TNumericLimits<double>::Max();
		RootOld = 0;
		for (int32 i = 0; i < N; ++i)
		{
			const double Z = OldComp[i].GetLocation().Z;
			if (Z < MinZ)
			{
				MinZ = Z;
				RootOld = i;
			}
		}
		Context.Info(FString::Printf(TEXT("OrganizeTreeSkeleton: root='%s' (auto, min Z = %.3f)."),
			*OldInfo[RootOld].Name.ToString(), MinZ), this, Out);
	}
	else
	{
		Context.Info(FString::Printf(TEXT("OrganizeTreeSkeleton: root='%s' (user override)."),
			*OldInfo[RootOld].Name.ToString()), this, Out);
	}

	// Place bones in order of distance to the root; each bone's parent is the nearest bone
	// already placed. Placed bones are never farther from the root, so every edge points outward.
	const FVector RootPos = OldComp[RootOld].GetLocation();
	TArray<double> DistToRootSq;
	DistToRootSq.SetNumUninitialized(N);
	for (int32 i = 0; i < N; ++i)
	{
		DistToRootSq[i] = FVector::DistSquared(OldComp[i].GetLocation(), RootPos);
	}

	TArray<int32> OrderByRootDist;
	OrderByRootDist.Reserve(N);
	for (int32 i = 0; i < N; ++i)
	{
		OrderByRootDist.Add(i);
	}
	OrderByRootDist.Sort([&DistToRootSq](int32 A, int32 B)
	{
		return DistToRootSq[A] < DistToRootSq[B];
	});

	// The first bone in OrderByRootDist is the root (DistToRootSq[RootOld] == 0).
	// If RootOld isn't first (ties / floating-point), force it first.
	if (OrderByRootDist[0] != RootOld)
	{
		const int32 RootOrderIdx = OrderByRootDist.Find(RootOld);
		if (RootOrderIdx != INDEX_NONE)
		{
			OrderByRootDist.Swap(0, RootOrderIdx);
		}
	}

	TArray<int32> NewToOld;
	TArray<int32> NewParentsNew;  // each new idx -> its parent's new idx
	TArray<int32> OldToNew;
	OldToNew.Init(INDEX_NONE, N);

	OldToNew[RootOld] = 0;
	NewToOld.Add(RootOld);
	NewParentsNew.Add(INDEX_NONE);

	for (int32 Step = 1; Step < N; ++Step)
	{
		const int32   CurOld = OrderByRootDist[Step];
		const FVector CurPos = OldComp[CurOld].GetLocation();

		// Closest already-placed bone (all of NewToOld so far).
		int32 BestPlacedOld = DataflowSkeletonNodes::FindNearestBone(CurPos, OldComp, NewToOld);
		if (BestPlacedOld == INDEX_NONE)
		{
			BestPlacedOld = RootOld;
		}

		OldToNew[CurOld] = NewToOld.Num();
		NewToOld.Add(CurOld);
		NewParentsNew.Add(OldToNew[BestPlacedOld]);
	}

	// Build the new ref-skeleton in placement order, so parents always precede children.
	FReferenceSkeleton NewRef;
	{
		// Pass the source skeleton so the modifier puts the mesh's virtual bones back.
		FReferenceSkeletonModifier Mod(NewRef, In->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
		for (int32 NewIdx = 0; NewIdx < NewToOld.Num(); ++NewIdx)
		{
			const int32 OldIdx       = NewToOld[NewIdx];
			const int32 ParentNewIdx = NewParentsNew[NewIdx];
			const int32 ParentOldIdx = (ParentNewIdx == INDEX_NONE) ? INDEX_NONE : NewToOld[ParentNewIdx];

			const FTransform ChildWorld  = OldComp[OldIdx];
			const FTransform ParentWorld = (ParentOldIdx == INDEX_NONE)
				? FTransform::Identity : OldComp[ParentOldIdx];
			const FTransform NewLocal    = ChildWorld.GetRelativeTransform(ParentWorld);

			FMeshBoneInfo NewInfo;
			NewInfo.Name        = OldInfo[OldIdx].Name;
			NewInfo.ExportName  = OldInfo[OldIdx].ExportName;
			NewInfo.ParentIndex = ParentNewIdx;
			Mod.Add(NewInfo, NewLocal, /*bAllowMultipleRoots=*/false);
		}
	}

	// Duplicate the input and remap the per-LOD bone-index arrays.
	USkeletalMesh* Copy = DuplicateObject<USkeletalMesh>(In.Get(), GetTransientPackage());
	if (!Copy)
	{
		Context.Warning(TEXT("OrganizeTreeSkeleton: DuplicateObject failed."), this, Out);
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

	Copy->SetRefSkeleton(NewRef);
	Copy->GetRefBasesInvMatrix().Empty();
	Copy->CalculateInvRefMatrices();

	Context.Info(FString::Printf(TEXT("OrganizeTreeSkeleton: rebuilt %d-bone hierarchy via distance-ordered greedy tree build."),
		NewToOld.Num()), this, Out);

	TObjectPtr<USkeletalMesh> Result = Copy;
	SetValue(Context, MoveTemp(Result), &SkeletalMesh);
}
