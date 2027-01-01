// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AttachSkeletonToMeshBoneDataflowNode.h"

#include "AnimationRuntime.h"
#include "Engine/SkeletalMesh.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"

FAttachSkeletonToMeshBoneDataflowNode::FAttachSkeletonToMeshBoneDataflowNode(const UE::Dataflow::FNodeParameters& InParam, FGuid InGuid)
	: FDataflowNode(InParam, InGuid)
{
	RegisterInputConnection(&SkeletonToAttach);
	RegisterInputConnection(&ExistingMesh);
	RegisterInputConnection(&TargetBoneName);
	RegisterOutputConnection(&SkeletalMeshOut, &ExistingMesh);
}

void FAttachSkeletonToMeshBoneDataflowNode::Evaluate(UE::Dataflow::FContext& Context, const FDataflowOutput* Out) const
{
	if (!Out->IsA(&SkeletalMeshOut))
	{
		return;
	}

	const FDataflowSkeleton&         InSkel = GetValue(Context, &SkeletonToAttach);
	const TObjectPtr<const USkeletalMesh>& InMesh = GetValue(Context, &ExistingMesh);
	const FString&                   TargetName = GetValue(Context, &TargetBoneName);

	TObjectPtr<USkeletalMesh> OutMesh = nullptr;

	if (!InMesh)
	{
		Context.Warning(TEXT("AttachSkeletonToMeshBone: ExistingMesh input is null"), this, Out);
		SetValue(Context, TObjectPtr<const USkeletalMesh>(OutMesh), &SkeletalMeshOut);
		return;
	}

	const FReferenceSkeleton& AttachRef = InSkel.GetRefSkeleton();
	const int32 AttachCount = AttachRef.GetRawBoneNum();
	if (AttachCount == 0)
	{
		Context.Warning(TEXT("AttachSkeletonToMeshBone: SkeletonToAttach is empty; passing existing mesh through"), this, Out);
		OutMesh = DuplicateObject<USkeletalMesh>(InMesh.Get(), GetTransientPackage());
		SetValue(Context, TObjectPtr<const USkeletalMesh>(OutMesh), &SkeletalMeshOut);
		return;
	}

	// Work on a transient copy of the input mesh.
	OutMesh = DuplicateObject<USkeletalMesh>(InMesh.Get(), GetTransientPackage());
	if (!OutMesh)
	{
		Context.Warning(TEXT("AttachSkeletonToMeshBone: DuplicateObject failed"), this, Out);
		SetValue(Context, TObjectPtr<const USkeletalMesh>(OutMesh), &SkeletalMeshOut);
		return;
	}

	const FReferenceSkeleton&    MeshRef        = OutMesh->GetRefSkeleton();
	const TArray<FMeshBoneInfo>& MeshInfo       = MeshRef.GetRawRefBoneInfo();
	const TArray<FTransform>&    MeshPose       = MeshRef.GetRawRefBonePose();
	const int32                  MeshBoneCount  = MeshRef.GetRawBoneNum();

	// Find the bone to attach under.
	int32 TargetMeshIdx = 0;  // default: mesh root
	if (!TargetName.IsEmpty())
	{
		bool bFound = false;
		for (int32 i = 0; i < MeshBoneCount; ++i)
		{
			if (MeshInfo[i].Name.ToString() == TargetName)
			{
				TargetMeshIdx = i;
				bFound = true;
				break;
			}
		}
		if (!bFound)
		{
			Context.Warning(FString::Printf(TEXT("AttachSkeletonToMeshBone: TargetBoneName='%s' not found in mesh '%s'; falling back to root '%s'"),
				*TargetName, *InMesh->GetName(), *MeshInfo[0].Name.ToString()), this, Out);
		}
	}

	// Component-space transforms for both skeletons, used to place the attached root.
	TArray<FTransform> MeshComp;
	TArray<FTransform> AttachComp;
	FAnimationRuntime::FillUpComponentSpaceTransforms(MeshRef, MeshPose, MeshComp);
	FAnimationRuntime::FillUpComponentSpaceTransforms(AttachRef, AttachRef.GetRawRefBonePose(), AttachComp);

	// New ref-skeleton: the mesh bones, then the attached bones. FReferenceSkeletonModifier::Add
	// asserts on a duplicate name, so clashing names get a numeric suffix first.
	TSet<FName> EmittedNames;
	int32 RenameCount = 0;
	auto MakeUniqueName = [&EmittedNames, &RenameCount](FName Desired) -> FName
	{
		if (!EmittedNames.Contains(Desired))
		{
			EmittedNames.Add(Desired);
			return Desired;
		}
		// Bump the FName number ("Bone" -> "Bone_2", "Bone_5" -> "Bone_6") until the name is free.
		FName Candidate = Desired;
		int32 Suffix = FMath::Max(2, NAME_INTERNAL_TO_EXTERNAL(Desired.GetNumber()) + 1);
		do
		{
			Candidate.SetNumber(NAME_EXTERNAL_TO_INTERNAL(Suffix++));
		} while (EmittedNames.Contains(Candidate));
		++RenameCount;
		EmittedNames.Add(Candidate);
		return Candidate;
	};

	// SetRefSkeleton below frees the array MeshInfo points at, so take the name we report now.
	const FString TargetMeshBoneName = MeshInfo[TargetMeshIdx].Name.ToString();

	FReferenceSkeleton NewRefSkel;
	{
		FReferenceSkeletonModifier Mod(NewRefSkel, OutMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());

		// Mesh bones keep their indices, so the sections' bone maps stay valid.
		for (int32 i = 0; i < MeshBoneCount; ++i)
		{
			FMeshBoneInfo Info = MeshInfo[i];
			Info.Name       = MakeUniqueName(Info.Name);
			Info.ExportName = Info.Name.ToString();
			Mod.Add(Info, MeshPose[i]);
		}

		// Attached bones: the root goes under TargetMeshIdx, the rest keep their parents (shifted).
		const TArray<FMeshBoneInfo>& AttachInfo = AttachRef.GetRawRefBoneInfo();
		const TArray<FTransform>&    AttachPose = AttachRef.GetRawRefBonePose();
		for (int32 i = 0; i < AttachCount; ++i)
		{
			FMeshBoneInfo Info = AttachInfo[i];
			if (!AttachedBonePrefix.IsEmpty())
			{
				const FString NewName = AttachedBonePrefix + Info.Name.ToString();
				Info.Name       = FName(*NewName);
				Info.ExportName = NewName;
			}
			Info.Name       = MakeUniqueName(Info.Name);
			Info.ExportName = Info.Name.ToString();

			FTransform Local;
			if (Info.ParentIndex == INDEX_NONE)
			{
				Info.ParentIndex = TargetMeshIdx;
				Local = AttachComp[i].GetRelativeTransform(MeshComp[TargetMeshIdx]);
			}
			else
			{
				Info.ParentIndex += MeshBoneCount;
				Local = AttachPose[i];
			}
			Mod.Add(Info, Local);
		}
	}

	if (RenameCount > 0)
	{
		Context.Warning(FString::Printf(TEXT("AttachSkeletonToMeshBone: %d bone(s) from SkeletonToAttach collided with existing mesh bone names and were auto-suffixed. Set AttachedBonePrefix to avoid this (e.g. 'creature_')."),
			RenameCount), this, Out);
	}

	// Apply the new ref-skeleton to the copy.
	OutMesh->SetRefSkeleton(NewRefSkel);
	OutMesh->GetRefBasesInvMatrix().Empty();
	OutMesh->CalculateInvRefMatrices();

	// The attached bones sit past the original mesh bones. Without them in each LOD's bone
	// lists the animation path never evaluates them, so add them and pull in their parents.
	{
		TArray<FBoneIndexType> AttachedIndices;
		AttachedIndices.Reserve(AttachCount);
		for (int32 i = 0; i < AttachCount; ++i)
		{
			AttachedIndices.Add(static_cast<FBoneIndexType>(MeshBoneCount + i));
		}

		auto AddAttachedBones = [&NewRefSkel, &AttachedIndices](TArray<FBoneIndexType>& Indices)
		{
			for (const FBoneIndexType B : AttachedIndices)
			{
				Indices.AddUnique(B);
			}
			NewRefSkel.EnsureParentsExistAndSort(Indices);
		};

#if WITH_EDITORONLY_DATA
		if (FSkeletalMeshModel* Model = OutMesh->GetImportedModel())
		{
			for (FSkeletalMeshLODModel& LOD : Model->LODModels)
			{
				AddAttachedBones(LOD.RequiredBones);
				AddAttachedBones(LOD.ActiveBoneIndices);
			}
		}
#endif

		if (FSkeletalMeshRenderData* RenderData = OutMesh->GetResourceForRendering())
		{
			for (FSkeletalMeshLODRenderData& LOD : RenderData->LODRenderData)
			{
				AddAttachedBones(LOD.RequiredBones);
				AddAttachedBones(LOD.ActiveBoneIndices);
			}
		}
	}

	Context.Info(FString::Printf(TEXT("AttachSkeletonToMeshBone: '%s' (%d bones) <- attaching %d bones under '%s' -> %d bones total"),
		*InMesh->GetName(), MeshBoneCount, AttachCount,
		*TargetMeshBoneName, MeshBoneCount + AttachCount), this, Out);

	SetValue(Context, TObjectPtr<const USkeletalMesh>(OutMesh), &SkeletalMeshOut);
}
