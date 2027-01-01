// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkeletonDataflowUtils.h"

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"

namespace DataflowSkeletonNodes
{
	int32 FindNearestBone(const FVector& Pos, TConstArrayView<FTransform> CompSpace,
		double* OutDistSq)
	{
		int32  BestIdx = INDEX_NONE;
		double BestDSq = TNumericLimits<double>::Max();
		for (int32 Index = 0; Index < CompSpace.Num(); ++Index)
		{
			const double DSq = FVector::DistSquared(Pos, CompSpace[Index].GetLocation());
			if (DSq < BestDSq)
			{
				BestDSq = DSq;
				BestIdx = Index;
			}
		}
		if (OutDistSq)
		{
			*OutDistSq = BestDSq;
		}
		return BestIdx;
	}

	int32 FindNearestBone(const FVector& Pos, TConstArrayView<FTransform> CompSpace,
		TConstArrayView<int32> Candidates, double* OutDistSq)
	{
		int32  BestIdx = INDEX_NONE;
		double BestDSq = TNumericLimits<double>::Max();
		for (const int32 Index : Candidates)
		{
			const double DSq = FVector::DistSquared(Pos, CompSpace[Index].GetLocation());
			if (DSq < BestDSq)
			{
				BestDSq = DSq;
				BestIdx = Index;
			}
		}
		if (OutDistSq)
		{
			*OutDistSq = BestDSq;
		}
		return BestIdx;
	}

	FName MakeUniqueBoneName(TSet<FName>& InOutEmitted, FName Desired, int32* OutRenameCount)
	{
		if (!InOutEmitted.Contains(Desired))
		{
			InOutEmitted.Add(Desired);
			return Desired;
		}

		FName Candidate = Desired;
		int32 Suffix = FMath::Max(2, NAME_INTERNAL_TO_EXTERNAL(Desired.GetNumber()) + 1);
		do
		{
			Candidate.SetNumber(NAME_EXTERNAL_TO_INTERNAL(Suffix++));
		} while (InOutEmitted.Contains(Candidate));

		if (OutRenameCount)
		{
			++(*OutRenameCount);
		}
		InOutEmitted.Add(Candidate);
		return Candidate;
	}

	void AssignTransientSkeleton(USkeletalMesh* Mesh)
	{
		if (!Mesh)
		{
			return;
		}

		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), USkeleton::StaticClass(), NAME_None, RF_Transient);
		Skeleton->MergeAllBonesToBoneTree(Mesh, /*bShowProgress=*/false);
		Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
	}

	bool HasVirtualBones(const FReferenceSkeleton& Skeleton)
	{
		return Skeleton.GetNum() > Skeleton.GetRawBoneNum();
	}
}
