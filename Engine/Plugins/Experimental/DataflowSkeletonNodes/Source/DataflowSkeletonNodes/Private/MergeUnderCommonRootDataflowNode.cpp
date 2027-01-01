// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MergeUnderCommonRootDataflowNode.h"

#include "AnimationRuntime.h"
#include "Engine/SkeletalMesh.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshMerge.h"
#include "SkeletalMeshMergeUtils.h"
#include "SkeletonDataflowUtils.h"
#include "UObject/Package.h"

FMergeUnderCommonRootDataflowNode::FMergeUnderCommonRootDataflowNode(const UE::Dataflow::FNodeParameters& InParam, FGuid InGuid)
	: FDataflowNode(InParam, InGuid)
{
	RegisterInputConnection(&BaseMesh);
	RegisterInputConnection(&AttachMesh);
	RegisterOutputConnection(&MergedMesh, &BaseMesh);
}

namespace
{
	// Rewrite Copy's ref-skeleton so PelvisName sits at index 0 (parent = none) and
	// every original bone shifts to +1, with original roots reparented to pelvis.
	// Also shifts BoneMap / RequiredBones / ActiveBoneIndices on every LODModel
	// to match. Mutates Copy in place. Problems are reported to Context on Node's Out.
	static bool InsertPelvisRoot(UE::Dataflow::FContext& Context, const FDataflowNode* Node, const FDataflowOutput* Out, USkeletalMesh* Copy, const FTransform& PelvisWorld, const FName PelvisName)
	{
		if (!Copy)
		{
			return false;
		}

		const FReferenceSkeleton OldRef = Copy->GetRefSkeleton(); // copy, not ref - replaced below
		const TArray<FMeshBoneInfo>& OldInfos = OldRef.GetRawRefBoneInfo();
		const TArray<FTransform>&    OldPoses = OldRef.GetRawRefBonePose();
		const int32 OldN = OldRef.GetRawBoneNum();

		// Safety: don't double-insert if Copy already has a bone with PelvisName.
		if (OldRef.FindBoneIndex(PelvisName) != INDEX_NONE)
		{
			Context.Warning(FString::Printf(TEXT("MergeUnderCommonRoot: source mesh '%s' already contains a bone named '%s' - aborting to avoid a collision."),
				*Copy->GetName(), *PelvisName.ToString()), Node, Out);
			return false;
		}

		// Build new ref-skeleton.
		FReferenceSkeleton NewRef;
		{
			// Pass the source skeleton so the modifier puts this mesh's virtual bones back.
			FReferenceSkeletonModifier Mod(NewRef, Copy->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());

			// Index 0: synthetic pelvis root, local == world (no parent).
			const FMeshBoneInfo PelvisInfo(PelvisName, PelvisName.ToString(), INDEX_NONE);
			Mod.Add(PelvisInfo, PelvisWorld);

			// Re-add every existing bone at index (i+1) with parent shifted by +1.
			// Original roots (ParentIndex == INDEX_NONE) reparent to pelvis (new index 0)
			// and their local transform is recomputed so world position is preserved.
			for (int32 i = 0; i < OldN; ++i)
			{
				FMeshBoneInfo NewInfo = OldInfos[i];
				const int32 OldParent = NewInfo.ParentIndex;
				NewInfo.ParentIndex = (OldParent == INDEX_NONE) ? 0 : (OldParent + 1);

				FTransform Local = OldPoses[i];
				if (OldParent == INDEX_NONE)
				{
					// Old root's local == world, so its new local is just that relative to the pelvis.
					Local = Local.GetRelativeTransform(PelvisWorld);
				}
				// Only the pelvis is a root.
				Mod.Add(NewInfo, Local, /*bAllowMultipleRoots=*/false);
			}
		}

		// Shift every bone index by +1 to match the new ref-skeleton layout.
		auto ShiftIndices = [](TArray<FBoneIndexType>& Indices)
		{
			for (FBoneIndexType& B : Indices)
			{
				B = static_cast<FBoneIndexType>(B + 1);
			}
		};

		// The pelvis is now index 0 and every bone list has to carry it, sorted.
		auto ShiftAndIncludePelvis = [&ShiftIndices](TArray<FBoneIndexType>& Indices)
		{
			ShiftIndices(Indices);
			Indices.AddUnique(static_cast<FBoneIndexType>(0));
			Indices.Sort();
		};

#if WITH_EDITORONLY_DATA
		if (FSkeletalMeshModel* Model = Copy->GetImportedModel())
		{
			for (FSkeletalMeshLODModel& LOD : Model->LODModels)
			{
				for (FSkelMeshSection& Sec : LOD.Sections)
				{
					ShiftIndices(Sec.BoneMap);
				}
				ShiftAndIncludePelvis(LOD.RequiredBones);
				ShiftAndIncludePelvis(LOD.ActiveBoneIndices);
			}
		}
#endif

		// FSkeletalMeshMerge resolves its sections through the render data, not the imported
		// model, so make sure we shift that too or the merged skin weights land on the wrong bones.
		if (FSkeletalMeshRenderData* RenderData = Copy->GetResourceForRendering())
		{
			RenderData->RemapBoneMaps([](FBoneIndexType Bone)
			{
				return static_cast<FBoneIndexType>(Bone + 1);
			});

			for (FSkeletalMeshLODRenderData& LOD : RenderData->LODRenderData)
			{
				ShiftAndIncludePelvis(LOD.RequiredBones);
				ShiftAndIncludePelvis(LOD.ActiveBoneIndices);
			}
		}

		Copy->SetRefSkeleton(NewRef);
		Copy->GetRefBasesInvMatrix().Empty();
		Copy->CalculateInvRefMatrices();
		return true;
	}
}

void FMergeUnderCommonRootDataflowNode::Evaluate(UE::Dataflow::FContext& Context, const FDataflowOutput* Out) const
{
	if (!Out->IsA(&MergedMesh))
	{
		return;
	}

	const TObjectPtr<const USkeletalMesh>& BaseM = GetValue(Context, &BaseMesh);
	const TObjectPtr<const USkeletalMesh>& AttachM = GetValue(Context, &AttachMesh);

	Context.Info(FString::Printf(TEXT("MergeUnderCommonRoot: BaseMesh is %s; AttachMesh is %s; RootBoneName='%s'."),
		BaseM   ? TEXT("set") : TEXT("NULL"),
		AttachM ? TEXT("set") : TEXT("NULL"),
		*RootBoneName.ToString()), this, Out);

	auto EmitNull = [this, &Context]()
	{
		TObjectPtr<const USkeletalMesh> Empty = nullptr;
		SetValue(Context, MoveTemp(Empty), &MergedMesh);
	};

	if (!BaseM || !AttachM)
	{
		Context.Warning(TEXT("MergeUnderCommonRoot: one or both inputs are null - returning nullptr."), this, Out);
		EmitNull();
		return;
	}

	// Compute pelvis world transform from BaseMesh's bone centroid.
	const FReferenceSkeleton& BaseRef = BaseM->GetRefSkeleton();
	TArray<FTransform> BaseComp;
	FAnimationRuntime::FillUpComponentSpaceTransforms(BaseRef, BaseRef.GetRefBonePose(), BaseComp);
	if (BaseComp.Num() == 0)
	{
		Context.Warning(TEXT("MergeUnderCommonRoot: BaseMesh has no bones - returning nullptr."), this, Out);
		EmitNull();
		return;
	}
	FVector Centroid = FVector::ZeroVector;
	for (const FTransform& T : BaseComp)
	{
		Centroid += T.GetLocation();
	}
	Centroid /= static_cast<double>(BaseComp.Num());
	const FTransform PelvisWorld(FQuat::Identity, Centroid);

	Context.Info(FString::Printf(TEXT("MergeUnderCommonRoot: pelvis centroid = (%f, %f, %f) from %d base bones."),
		Centroid.X, Centroid.Y, Centroid.Z, BaseComp.Num()), this, Out);

	// Duplicate each input into the transient package and rewrite its ref-skeleton.
	USkeletalMesh* BaseCopy   = DuplicateObject<USkeletalMesh>(BaseM.Get(),   GetTransientPackage());
	USkeletalMesh* AttachCopy = DuplicateObject<USkeletalMesh>(AttachM.Get(), GetTransientPackage());
	if (!BaseCopy || !AttachCopy)
	{
		Context.Warning(TEXT("MergeUnderCommonRoot: DuplicateObject failed for one of the inputs."), this, Out);
		EmitNull();
		return;
	}

	if (!InsertPelvisRoot(Context, this, Out, BaseCopy, PelvisWorld, RootBoneName) ||
		!InsertPelvisRoot(Context, this, Out, AttachCopy, PelvisWorld, RootBoneName))
	{
		EmitNull();
		return;
	}

	// Build the output and run FSkeletalMeshMerge. Bone unification is by name, so
	// the identically-named pelvis bone in both inputs collapses to one in the output.
	USkeletalMesh* OutMesh = NewObject<USkeletalMesh>(GetTransientPackage(), USkeletalMesh::StaticClass(), NAME_None, RF_Transient);

	TArray<USkeletalMesh*> Sources;
	Sources.Add(BaseCopy);
	Sources.Add(AttachCopy);
	TArray<FSkelMeshMergeSectionMapping> NoSectionMap;

	FSkeletalMeshMerge Merger(OutMesh, Sources, NoSectionMap, /*StripTopLODs=*/0);
	const bool bSuccess = Merger.DoMerge();

	if (bSuccess)
	{
		DataflowSkeletonNodes::PopulateImportedModelFromSources(Context, this, Out, OutMesh, Sources);

		// The merge leaves the output with no USkeleton, which ordinary animation needs.
		DataflowSkeletonNodes::AssignTransientSkeleton(OutMesh);

		Context.Info(FString::Printf(TEXT("MergeUnderCommonRoot: merged %d source meshes; output has %d bones."),
			Sources.Num(), OutMesh->GetRefSkeleton().GetNum()), this, Out);
		TObjectPtr<const USkeletalMesh> Result = OutMesh;
		SetValue(Context, MoveTemp(Result), &MergedMesh);
	}
	else
	{
		Context.Warning(TEXT("MergeUnderCommonRoot: FSkeletalMeshMerge::DoMerge() returned false."), this, Out);
		EmitNull();
	}
}
