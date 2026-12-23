// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NaniteEncodeAssemblies.h"

#include "ClusterDAG.h"
#include "Matrix3x4.h"
#include "NaniteDefinitions.h"
#include "NaniteEncodeShared.h"
#include "Rendering/NaniteResourceData.h"

namespace Nanite
{

void EncodeAssemblyData(const FClusterDAG& ClusterDAG, FResources& Resources)
{
	const int32 NumTransforms = ClusterDAG.AssemblyInstanceData.Num();
	if (NumTransforms > 0)
	{
		// Encode the transforms into 4x3 transposed
		// TODO: Nanite-Assemblies - Remove shear here by making matrices orthogonal?
		check(NumTransforms <= NANITE_HIERARCHY_MAX_ASSEMBLY_TRANSFORMS); // should have been handled already
		Resources.AssemblyTransforms.SetNumUninitialized(NumTransforms);
		for( int i = 0; i < NumTransforms; i++ )
		{
			TransposeTransform( Resources.AssemblyTransforms[i], ClusterDAG.AssemblyInstanceData[i].Transform );
		}

		if (ClusterDAG.AssemblyBoneInfluences.Num() > 0)
		{
			// Build a look up table and influence data for each instance
			Resources.AssemblyBoneAttachmentData.Reserve(NumTransforms + ClusterDAG.AssemblyBoneInfluences.Num());
			Resources.AssemblyBoneAttachmentData.SetNumUninitialized(NumTransforms);
			for (int i = 0; i < NumTransforms; i++)
			{
				const FAssemblyInstanceData& InstanceData = ClusterDAG.AssemblyInstanceData[i];

				uint32 PackedHeader = InstanceData.NumBoneInfluences << 24u;
				if (InstanceData.NumBoneInfluences == 1)
				{
					// Encode the only bone influence into the lookup entry directly to avoid an unnecessary dependent load in the shader
					const FVector2f& BoneInfluence = ClusterDAG.AssemblyBoneInfluences[InstanceData.FirstBoneInfluence];
					PackedHeader |= (uint32(BoneInfluence.X) & 0xFFFFFFu);
				}
				else if (InstanceData.NumBoneInfluences > 1)
				{
					const uint32 InfluenceOffset = Resources.AssemblyBoneAttachmentData.Num() - NumTransforms;
					PackedHeader |= (InfluenceOffset & 0xFFFFFu);
					
					for (uint32 InfluenceIndex = 0; InfluenceIndex < InstanceData.NumBoneInfluences; ++ InfluenceIndex)
					{
						const FVector2f& BoneInfluence = ClusterDAG.AssemblyBoneInfluences[InstanceData.FirstBoneInfluence + InfluenceIndex];
						Resources.AssemblyBoneAttachmentData.Emplace((uint32(BoneInfluence.X) << 8u) | (uint32(BoneInfluence.Y) & 0xFFu));
					}
				}

				Resources.AssemblyBoneAttachmentData[i] = PackedHeader;
			}
		}
	}
}

// Records where each assembly part's clusters start and which transforms instance it, so the runtime can map clusters and assembly transforms to their part (see FResources::GetAssemblyPartIndex).
// Page assignment sorts cluster groups by assembly part first (the base mesh sorts before part 0), 
// so each part's clusters form one contiguous run in (page, cluster) order and its first cluster is enough to locate all of them.
// Every assembly gets a layout: non-contiguous parts mean page assignment broke that ordering, and fail the build.
void EncodeAssemblyPartLayout(const FClusterDAG& ClusterDAG, const TArray<FPage>& Pages, const TArray<FClusterGroupPart>& GroupParts, FResources& Resources)
{
	Resources.AssemblyPartFirstClusters.Reset();
	Resources.AssemblyPartFirstTransforms.Reset();
	Resources.ResourceFlags &= ~NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT;

	const int32 NumAssemblyParts = ClusterDAG.AssemblyPartData.Num();
	if (NumAssemblyParts == 0)
	{
		return;
	}

	check(NumAssemblyParts <= NANITE_HIERARCHY_MAX_ASSEMBLY_TRANSFORMS);

	TArray<uint32> FirstClusters;
	TArray<uint32> FirstTransforms;
	FirstClusters.Reserve(NumAssemblyParts);
	FirstTransforms.Reserve(NumAssemblyParts);

	// Parts with no clusters (e.g. all their groups trimmed) start where the next part starts, 
	// so they own an empty cluster run but still own their transforms.
	auto AddPartsUpTo = [&ClusterDAG, &FirstClusters, &FirstTransforms](int32 EndAssemblyPartIndex, uint32 FirstClusterLocation)
	{
		for (int32 AssemblyPartIndex = FirstClusters.Num(); AssemblyPartIndex < EndAssemblyPartIndex; AssemblyPartIndex++)
		{
			const FAssemblyPartData& PartData = ClusterDAG.AssemblyPartData[AssemblyPartIndex];
			check(FirstTransforms.IsEmpty() || PartData.FirstInstance > FirstTransforms.Last());

			FirstClusters.Add(FirstClusterLocation);
			FirstTransforms.Add(PartData.FirstInstance);
		}
	};

	int32 CurrentAssemblyPartIndex = INDEX_NONE;	// The base mesh comes first
	for (int32 PageIndex = 0; PageIndex < Pages.Num(); PageIndex++)
	{
		const FPage& Page = Pages[PageIndex];
		for (uint32 i = 0; i < Page.PartsNum; i++)
		{
			const FClusterGroupPart& GroupPart = GroupParts[Page.PartsStartIndex + i];
			check(GroupPart.PageIndex == uint32(PageIndex));

			const uint32 GroupAssemblyPartIndex = ClusterDAG.Groups[GroupPart.GroupIndex].AssemblyPartIndex;
			const int32 AssemblyPartIndex = (GroupAssemblyPartIndex == MAX_uint32) ? INDEX_NONE : int32(GroupAssemblyPartIndex);
			if (AssemblyPartIndex == CurrentAssemblyPartIndex)
			{
				continue;
			}

			checkf(AssemblyPartIndex > CurrentAssemblyPartIndex, TEXT("Nanite assembly part clusters are not contiguous (part %d follows part %d). Page assignment must sort cluster groups by assembly part first."),
				AssemblyPartIndex, CurrentAssemblyPartIndex);

			AddPartsUpTo(AssemblyPartIndex + 1, FResources::PackAssemblyPartClusterLocation(PageIndex, GroupPart.PageClusterOffset));
			CurrentAssemblyPartIndex = AssemblyPartIndex;
		}
	}

	// Trailing parts with no clusters start past the last page.
	AddPartsUpTo(NumAssemblyParts, FResources::PackAssemblyPartClusterLocation(Pages.Num(), 0));

	Resources.AssemblyPartFirstClusters = MoveTemp(FirstClusters);
	Resources.AssemblyPartFirstTransforms = MoveTemp(FirstTransforms);
	Resources.ResourceFlags |= NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT;
}

} // namespace Nanite
