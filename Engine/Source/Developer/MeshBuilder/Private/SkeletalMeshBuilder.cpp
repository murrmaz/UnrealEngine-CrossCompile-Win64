// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkeletalMeshBuilder.h"

#include "Algo/Sort.h"
#include "Algo/Unique.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimSequenceHelpers.h"
#include "Animation/AttributesRuntime.h"
#include "Animation/MorphTarget.h"
#include "Animation/Skeleton.h"
#include "AnimationRuntime.h"
#include "Async/ParallelFor.h"
#include "BonePose.h"
#include "BoneWeights.h"
#include "IMeshReductionInterfaces.h"
#include "IMeshReductionManagerModule.h"
#include "Misc/MemStack.h"
#include "Modules/ModuleManager.h"
#include "MeshBoneReduction.h"
#include "Engine/EngineTypes.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshLODSettings.h"
#include "Engine/SkinnedAssetCommon.h"
#include "PhysicsEngine/BodySetup.h"
#include "MeshDescription.h"
#include "MeshAttributes.h"
#include "MeshDescriptionHelper.h"
#include "MeshBuild.h"
#include "SkeletalMeshAttributes.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "GPUSkinVertexFactory.h"
#include "Misc/ScopedSlowTask.h"
#include "LODUtilities.h"
#include "ClothingAsset.h"
#include "MeshUtilities.h"
#include "MeshUtilitiesCommon.h"
#include "EditorFramework/AssetImportData.h"
#include "Interfaces/ITargetPlatform.h"
#include "HAL/IConsoleManager.h"
#include "NaniteBuilder.h"
#include "NaniteDefinitions.h"
#include "OverlappingCorners.h"
#include "NaniteHelper.h"
#include "SkeletalMeshOperations.h"
#include "StaticMeshOperations.h"
#include "Tasks/Task.h"
#include "IndexBufferOptimization.h"
#include "Logging/StructuredLog.h"
#include "Rendering/NaniteResources.h"
#include "RenderUtils.h"
#include "Nanite/NaniteEngineUtilities.h"
#include "Nanite/NaniteMeshDataStats.h"
#include "UObject/Package.h"
DEFINE_LOG_CATEGORY(LogSkeletalMeshBuilder);

#define LOCTEXT_NAMESPACE "SkeletalMeshBuilder"

namespace UE::SkeletalMeshBuilder
{

// Transient vertex-instance attributes seeded on a mutable copy of a source mesh before compaction or reduction,
// so that VertexToVertexInstanceMap and MeshToImportVertexMap on the built LOD model always map back to the
// original FMeshDescription on the source model (even after MikkTSpace compaction or chained LOD reductions).
// Both are stored on VertexInstance so they are replayed together at the Wedge level, preserving the invariant
// SourceMesh.GetVertexInstanceVertex(VertexToVertexInstanceMap[i]) == MeshToImportVertexMap[i].
static const FName SourceVertexInstanceIDAttributeName(TEXT("SkeletalMeshBuilder_SourceVertexInstanceID"));
static const FName SourceVertexIDAttributeName(TEXT("SkeletalMeshBuilder_SourceVertexID"));

static void SeedSourceElementIDAttributes(FMeshDescription& InOutMesh)
{
	if (InOutMesh.VertexInstanceAttributes().HasAttribute(SourceVertexInstanceIDAttributeName)
		&& InOutMesh.VertexInstanceAttributes().HasAttribute(SourceVertexIDAttributeName))
	{
		return;
	}

	TVertexInstanceAttributesRef<int32> SourceVertexInstanceIDs =
		InOutMesh.VertexInstanceAttributes().RegisterAttribute<int32>(SourceVertexInstanceIDAttributeName, 1, INDEX_NONE, EMeshAttributeFlags::Transient);
	TVertexInstanceAttributesRef<int32> SourceVertexIDs =
		InOutMesh.VertexInstanceAttributes().RegisterAttribute<int32>(SourceVertexIDAttributeName, 1, INDEX_NONE, EMeshAttributeFlags::Transient);

	for (const FVertexInstanceID VertexInstanceID : InOutMesh.VertexInstances().GetElementIDs())
	{
		SourceVertexInstanceIDs[VertexInstanceID] = VertexInstanceID.GetValue();
		SourceVertexIDs[VertexInstanceID] = InOutMesh.GetVertexInstanceVertex(VertexInstanceID).GetValue();
	}
}

// Helper class that makes a copy of the original mesh description if a mutable copy
// is required and returns that instead.
class FMutableMeshDescription
{
	const FMeshDescription& MeshDescription;
	TOptional<FMeshDescription> MutableMeshDescription;
	bool bLocked = false;
	
public:
	FMutableMeshDescription(const FMeshDescription& InMeshDescription) :
		MeshDescription(InMeshDescription)
	{}

	const FMeshDescription& Get() const
	{
		if (MutableMeshDescription.IsSet())
		{
			return MutableMeshDescription.GetValue();
		}
		return MeshDescription;
	}

	FMeshDescription& GetMutable()
	{
		// Safety. If the mesh has been locked from mutability, then we can't ask for it later.
		check(!bLocked);
		if (!MutableMeshDescription.IsSet())
		{
			MutableMeshDescription = MeshDescription;
		}

		return MutableMeshDescription.GetValue();
	}

	void Lock()
	{
		bLocked = true;
	}

	// Reading a mesh description builds its indexers when they are out of date, which a mutable copy starts out with. This builds
	// them up front, for a mesh that is going to be read from several threads at once.
	void BuildIndexers()
	{
		if (MutableMeshDescription.IsSet())
		{
			MutableMeshDescription->BuildIndexers();
		}
	}
};


static int32 GetMaxBoneInfluences(
	const IMeshUtilities::MeshBuildOptions& InBuildOptions
	)
{
	const int32 MaxBoneInfluencesFromProjectSettings = FGPUBaseSkinVertexFactory::UseUnlimitedBoneInfluences(MAX_TOTAL_INFLUENCES, InBuildOptions.TargetPlatform) ? MAX_TOTAL_INFLUENCES : EXTRA_BONE_INFLUENCES;
	const int32 MaxBoneInfluencesFromAsset = FGPUBaseSkinVertexFactory::GetBoneInfluenceLimitForAsset(InBuildOptions.BoneInfluenceLimit, InBuildOptions.TargetPlatform);

	//Get the maximum allow bone influence, so we can cut lowest weight properly and get the same result has the sk build
	return FMath::Min(MaxBoneInfluencesFromProjectSettings, MaxBoneInfluencesFromAsset);
}

static void EnsureMeshHasValidNormals(
	FMutableMeshDescription &InOutMutableMesh,
	const FString& InMeshPath,
	const IMeshUtilities::MeshBuildOptions& InBuildOptions,
	bool& bOutMorphNormalsNeedRebuilding
	)
{
	bool bInvalidNormals = false;
	bool bInvalidTangents = false;
	bool bAllNormalsInvalid = true;
	bOutMorphNormalsNeedRebuilding = false;

	FSkeletalMeshConstAttributes Attributes(InOutMutableMesh.Get());
	TArrayView<const FVector3f> VertexInstanceNormals = Attributes.GetVertexInstanceNormals().GetRawArray();
	TArrayView<const FVector3f> VertexInstanceTangents = Attributes.GetVertexInstanceTangents().GetRawArray();
	for (const FVertexInstanceID VertexInstanceID : InOutMutableMesh.Get().VertexInstances().GetElementIDs())
	{
		const bool bVertexNormalInvalid = VertexInstanceNormals[VertexInstanceID].IsNearlyZero() || VertexInstanceNormals[VertexInstanceID].ContainsNaN();
		bInvalidNormals |= bVertexNormalInvalid;
		bAllNormalsInvalid &= bVertexNormalInvalid;
		bInvalidTangents |= VertexInstanceTangents[VertexInstanceID].IsNearlyZero() || VertexInstanceTangents[VertexInstanceID].ContainsNaN();

		// If we've detected busted normals and tangents (and at least one valid normal), we can bail early.
		if (bInvalidNormals && bInvalidTangents && !bAllNormalsInvalid)
		{
			break;
		}
	}

	// Rebuild normals/tangents if there are any invalid ones or the build settings request it.
	// Only force-clear existing normals/tangents when the build settings explicitly request recomputation;
	// when repairing invalid entries with recompute disabled, sanitize only the invalid entries so valid
	// authored normals/tangents are preserved (matching legacy MeshUtilities::Skeletal_ComputeTangents).
	const bool bRecomputeNormals = bInvalidNormals || InBuildOptions.bComputeNormals;
	const bool bRecomputeTangents = bInvalidTangents || InBuildOptions.bComputeTangents;
	if (bRecomputeNormals || bRecomputeTangents)
	{
		bool bMorphTargetsCustomNormals = false;
		for (FName MorphTargetName: Attributes.GetMorphTargetNames())
		{
			if (Attributes.HasMorphTargetNormalsAttribute(MorphTargetName))
			{
				bMorphTargetsCustomNormals = true;
				break;
			}
		}

		// Force-rebuilding morph target normals is only needed when existing authored base normals were
		// explicitly overwritten by build settings (making existing morph normal deltas stale relative to
		// the new base normals). When base normals were missing altogether (e.g. USD meshes with authored
		// BlendShape normalOffsets) or only isolated invalid base normals were repaired, preserve custom
		// morph target normal deltas (matching legacy FLODUtilities::BuildMorphTargets).
		const bool bOverwroteAuthoredBaseNormals = InBuildOptions.bComputeNormals && !bAllNormalsInvalid;

		// Let the user know that the mesh has invalid normals/tangents so that they can be fixed.
		if (bInvalidNormals || bInvalidTangents)
		{
			if (bMorphTargetsCustomNormals && bOverwroteAuthoredBaseNormals)
			{
				UE_LOGFMT(LogSkeletalMeshBuilder, Warning,
					"{MeshPath}: Invalid surface normals or tangents found. Those will instead be rebuilt from the surface shape, which may result in unwanted visuals. Any custom morph target normals will be ignored as well.",
					InMeshPath);
			}
			else
			{
				UE_LOGFMT(LogSkeletalMeshBuilder, Warning,
					"{MeshPath}: Invalid surface normals or tangents found. Those will instead be rebuilt from the surface shape, which may result in unwanted visuals.",
					InMeshPath);
			}
		}
		else if (bMorphTargetsCustomNormals && bOverwroteAuthoredBaseNormals)
		{
			UE_LOGFMT(LogSkeletalMeshBuilder, Warning,
				"{MeshPath}: Normals requested to be rebuilt, any custom morph target normals will be recomputed as well, which may result in unwanted visuals.",
				InMeshPath);
		}

		bOutMorphNormalsNeedRebuilding = bOverwroteAuthoredBaseNormals;

		// Always recompute triangle normals/tangents from current vertex positions so edited meshes don't reuse stale values.
		const bool bUnregisterTriangleNormals = !Attributes.GetTriangleNormals().IsValid() || !Attributes.GetTriangleTangents().IsValid();
		{
			FMeshDescription& MutableMesh = InOutMutableMesh.GetMutable();
			// ComputeTangentsAndNormals (MikkTSpace) compacts sparse meshes, renumbering vertex and vertex-instance IDs.
			// Seed the original IDs beforehand so VertexToVertexInstanceMap / MeshToImportVertexMap stay anchored to the source mesh.
			if (MutableMesh.NeedsCompact())
			{
				UE::SkeletalMeshBuilder::SeedSourceElementIDAttributes(MutableMesh);
			}
			FSkeletalMeshAttributes MutableAttributes(MutableMesh);
			if (!bUnregisterTriangleNormals)
			{
				// ComputeTriangleTangentsAndNormals skips nonzero entries, so zero existing triangle normals first.
				TArrayView<FVector3f> TriangleNormals = MutableAttributes.GetTriangleNormals().GetRawArray();
				FMemory::Memzero(TriangleNormals.GetData(), TriangleNormals.Num() * sizeof(FVector3f));
			}
			// Zero out NaN/nearly-zero entries when repairing without force-clearing so ComputeTangentsAndNormals
			// only recomputes the invalid vertex instances and preserves all valid authored values.
			if ((bInvalidNormals && !InBuildOptions.bComputeNormals) || (bInvalidTangents && !InBuildOptions.bComputeTangents))
			{
				TArrayView<FVector3f> MutableNormals = MutableAttributes.GetVertexInstanceNormals().GetRawArray();
				TArrayView<FVector3f> MutableTangents = MutableAttributes.GetVertexInstanceTangents().GetRawArray();
				TArrayView<float> MutableBinormalSigns = MutableAttributes.GetVertexInstanceBinormalSigns().GetRawArray();
				for (const FVertexInstanceID VertexInstanceID : MutableMesh.VertexInstances().GetElementIDs())
				{
					if (bInvalidNormals && !InBuildOptions.bComputeNormals
						&& (MutableNormals[VertexInstanceID].IsNearlyZero() || MutableNormals[VertexInstanceID].ContainsNaN()))
					{
						MutableNormals[VertexInstanceID] = FVector3f::ZeroVector;
					}
					if (bInvalidTangents && !InBuildOptions.bComputeTangents
						&& (MutableTangents[VertexInstanceID].IsNearlyZero() || MutableTangents[VertexInstanceID].ContainsNaN()))
					{
						MutableTangents[VertexInstanceID] = FVector3f::ZeroVector;
						MutableBinormalSigns[VertexInstanceID] = 0.0f;
					}
				}
			}
			FStaticMeshOperations::ComputeTriangleTangentsAndNormals(MutableMesh);
		}

		// ComputeTangentsAndNormals averages connected triangles per vertex ID (not across separate coincident vertex IDs).
		EComputeNTBsFlags ComputeNTBsOptions = EComputeNTBsFlags::None;
		ComputeNTBsOptions |= InBuildOptions.bComputeNormals ? EComputeNTBsFlags::Normals : EComputeNTBsFlags::None;
		ComputeNTBsOptions |= InBuildOptions.bComputeTangents ? EComputeNTBsFlags::Tangents : EComputeNTBsFlags::None;
		ComputeNTBsOptions |= InBuildOptions.bUseMikkTSpace ? EComputeNTBsFlags::UseMikkTSpace : EComputeNTBsFlags::None;
		ComputeNTBsOptions |= InBuildOptions.bComputeWeightedNormals ? EComputeNTBsFlags::WeightedNTBs : EComputeNTBsFlags::None;
		ComputeNTBsOptions |= InBuildOptions.bRemoveDegenerateTriangles ? EComputeNTBsFlags::IgnoreDegenerateTriangles : EComputeNTBsFlags::None;

		FStaticMeshOperations::ComputeTangentsAndNormals(InOutMutableMesh.GetMutable(), ComputeNTBsOptions);

		// Unregister the generated triangle normals, since we don't need them anymore.
		if (bUnregisterTriangleNormals)
		{
			FSkeletalMeshAttributes MutableAttributes(InOutMutableMesh.GetMutable());
			MutableAttributes.UnregisterTriangleNormalAndTangentAttributes();
		}
	}
}

static void EnsureMorphsHaveValidNormals(
	FMutableMeshDescription &InOutMutableMesh,
	const IMeshUtilities::MeshBuildOptions& InBuildOptions,
	bool bForceFullRebuild
	)
{
	FSkeletalMeshOperations::RecomputeMorphTargetNormals(
		InOutMutableMesh.Get(),
		[&InOutMutableMesh]() -> FMeshDescription& { return InOutMutableMesh.GetMutable(); },
		InBuildOptions.bComputeWeightedNormals,
		bForceFullRebuild,
		InBuildOptions.OverlappingThresholds.ThresholdPosition);
}


static void ComputeBoneMapping(
	const FMeshDescription& InMeshDescription,
	const FString& InMeshPath,
	const FReferenceSkeleton& InRefSkeleton,
	TArray<int32>& OutMeshBoneToRefSkelBoneIndexMap
	)
{
	TArray<FName> MissingBones;
	FSkeletalMeshOperations::ComputeBoneMapping(
		InMeshDescription,
		InRefSkeleton.GetRawRefBoneNames(),
		OutMeshBoneToRefSkelBoneIndexMap,
		&MissingBones);

	if (!MissingBones.IsEmpty())
	{
		UE_LOGFMT(LogSkeletalMeshBuilder, Warning, "{MeshPath}: The mesh has skin bindings to bones ({Bones}) which do not exist on the reference skeleton. These bindings will be replaced with the root bone.",
			InMeshPath, FString::JoinBy(MissingBones, TEXT(", "), [](const FName BoneName) { return BoneName.ToString(); }));
	}
}


static void EnsureBoneWeightsAreValid(
	FMutableMeshDescription &InOutMutableMesh,
	const FString& InMeshPath,
	const FReferenceSkeleton& InRefSkeleton,
	TArray<int32>& InOutMeshBoneToRefSkelBoneIndexMap
	)
{
	// Check if there are any skin weights that require pruning and/or re-normalization.
	FSkeletalMeshConstAttributes MeshAttributes(InOutMutableMesh.Get());
	TArray<FName> ProfileNames = MeshAttributes.GetSkinWeightProfileNames();
	TArray<bool> InvalidProfiles;
	InvalidProfiles.SetNumZeroed(ProfileNames.Num());
	
	ParallelFor(ProfileNames.Num(), [&Mesh=InOutMutableMesh.Get(), &ProfileNames, &InvalidProfiles, &InOutMeshBoneToRefSkelBoneIndexMap](int32 ProfileIndex)
		{
			using namespace UE::AnimationCore;

			// Each profile has its own entry, so no two threads write to the same one.
			bool& bOutInvalidProfile = InvalidProfiles[ProfileIndex];

			FSkeletalMeshConstAttributes MeshAttributes(Mesh);
			FSkinWeightsVertexAttributesConstRef SkinWeights = MeshAttributes.GetVertexSkinWeights(ProfileNames[ProfileIndex]);
			for (const FVertexID VertexID: Mesh.Vertices().GetElementIDs())
			{
				FVertexBoneWeightsConst BoneWeights = SkinWeights.Get(VertexID);
				if (BoneWeights.Num() == 0)
				{
					bOutInvalidProfile = true;
					return;
				}

				for (const FBoneWeight BW: BoneWeights)
				{
					const int32 BoneIndex = BW.GetBoneIndex();
					if (BoneIndex >= InOutMeshBoneToRefSkelBoneIndexMap.Num() || InOutMeshBoneToRefSkelBoneIndexMap[BoneIndex] == INDEX_NONE)
					{
						bOutInvalidProfile = true;
						return;
					}
				}
			}

			bOutInvalidProfile = false;
		});

	TArray<FName> BrokenProfileNames;
	for (int32 Index = 0; Index < ProfileNames.Num(); ++Index)
	{
		if (InvalidProfiles[Index])
		{
			BrokenProfileNames.Add(ProfileNames[Index]);
		}
	}


	if (!BrokenProfileNames.IsEmpty())
	{
		FString Profiles = FString::JoinBy(BrokenProfileNames, TEXT(", "), [](FName ProfileName) { return ProfileName.ToString(); });
		UE_LOGFMT(LogSkeletalMeshBuilder, Warning, "{MeshPath}: The following skin weight profiles contain erroneous bindings: {Profiles}. Invalid bone bindings will be removed and empty bindings re-assigned to the root bone.",
			InMeshPath, Profiles);

		FMeshDescription& MutableMesh = InOutMutableMesh.GetMutable();

		// Find the mesh bone ID that maps to reference-skeleton root bone 0. If the mesh's bone list omits the root bone,
		// add it so empty bindings are genuinely bound to the reference root rather than whatever bone happens to be at ID 0.
		int32 RootBoneIndex = INDEX_NONE;
		for (int32 MeshBoneIndex = 0; MeshBoneIndex < InOutMeshBoneToRefSkelBoneIndexMap.Num(); ++MeshBoneIndex)
		{
			if (InOutMeshBoneToRefSkelBoneIndexMap[MeshBoneIndex] == 0)
			{
				RootBoneIndex = MeshBoneIndex;
				break;
			}
		}
		if (RootBoneIndex == INDEX_NONE)
		{
			FSkeletalMeshAttributes MutableAttributes(MutableMesh);
			const FBoneID NewRootBoneID = MutableAttributes.CreateBone();
			if (InRefSkeleton.GetRawBoneNum() > 0)
			{
				MutableAttributes.GetBoneNames().Set(NewRootBoneID, InRefSkeleton.GetBoneName(0));
			}
			RootBoneIndex = NewRootBoneID.GetValue();
			if (RootBoneIndex >= InOutMeshBoneToRefSkelBoneIndexMap.Num())
			{
				const int32 OldNum = InOutMeshBoneToRefSkelBoneIndexMap.Num();
				InOutMeshBoneToRefSkelBoneIndexMap.SetNum(RootBoneIndex + 1);
				for (int32 i = OldNum; i < RootBoneIndex; ++i)
				{
					InOutMeshBoneToRefSkelBoneIndexMap[i] = INDEX_NONE;
				}
			}
			InOutMeshBoneToRefSkelBoneIndexMap[RootBoneIndex] = 0;
		}
		const FBoneIndexType RootBone = static_cast<FBoneIndexType>(RootBoneIndex);

		ParallelFor(BrokenProfileNames.Num(), [&Mesh=MutableMesh, &BrokenProfileNames, &InOutMeshBoneToRefSkelBoneIndexMap, RootBone](int32 ProfileIndex)
			{
				using namespace UE::AnimationCore;

				constexpr float RootBoneWeight = 1.0f;

				FSkeletalMeshAttributes MeshAttributes(Mesh);
				FSkinWeightsVertexAttributesRef SkinWeights = MeshAttributes.GetVertexSkinWeights(BrokenProfileNames[ProfileIndex]);
				TArray<FBoneIndexType> InvalidBones;
				for (const FVertexID VertexID: Mesh.Vertices().GetElementIDs())
				{
					InvalidBones.Empty();
					FVertexBoneWeights BoneWeights = SkinWeights.Get(VertexID);

					for (FBoneWeight BW: BoneWeights)
					{
						const int32 BoneIndex = BW.GetBoneIndex();
						if (BoneIndex >= InOutMeshBoneToRefSkelBoneIndexMap.Num() || InOutMeshBoneToRefSkelBoneIndexMap[BoneIndex] == INDEX_NONE)
						{
							InvalidBones.Add(BoneIndex);
						}
					}

					for (FBoneIndexType BoneIndex: InvalidBones)
					{
						BoneWeights.RemoveBoneWeight(BoneIndex);
					}
					if (BoneWeights.Num() == 0)
					{
						BoneWeights.SetBoneWeights(&RootBone, &RootBoneWeight, 1);
					}
				}
			});
	}
}


static void EnsureBoneWeightsAreNormalizedAndPruned(
	FMutableMeshDescription &InOutMutableMesh,
	const IMeshUtilities::MeshBuildOptions& InBuildOptions
	)
{
	const int32 BoneInfluenceLimit = GetMaxBoneInfluences(InBuildOptions);

	// Mark if any profile needs pruning. If any profile is found having non-normalized or excessive weight counts,
	// we process all the profiles. This can be changed in the future, if the need arises.
	std::atomic<bool> bNeedsPruning(false);

	// Check if there are any skin weights that require pruning and/or re-normalization.
	FSkeletalMeshConstAttributes MeshAttributes(InOutMutableMesh.Get());
	TArray<FName> ProfileNames = MeshAttributes.GetSkinWeightProfileNames();

	ParallelFor(ProfileNames.Num(), [&Mesh=InOutMutableMesh.Get(), BoneInfluenceLimit, &ProfileNames, &bNeedsPruning](int32 ProfileIndex)
		{
			using namespace UE::AnimationCore;

			if (bNeedsPruning.load(std::memory_order_relaxed))
			{
				return;
			}

			FSkeletalMeshConstAttributes MeshAttributes(Mesh);
			FSkinWeightsVertexAttributesConstRef SkinWeights = MeshAttributes.GetVertexSkinWeights(ProfileNames[ProfileIndex]);
			for (const FVertexID VertexID: Mesh.Vertices().GetElementIDs())
			{
				FVertexBoneWeightsConst BoneWeights = SkinWeights.Get(VertexID);
				if (BoneWeights.Num() > BoneInfluenceLimit)
				{
					bNeedsPruning.store(true, std::memory_order_relaxed);
					return;
				}

				int32 TotalWeight = 0;
				int32 LastWeight = std::numeric_limits<int32>::max();

				for (const FBoneWeight BW: BoneWeights)
				{
					const int32 BoneWeight = BW.GetRawWeight();
					TotalWeight += BoneWeight;
					if (BoneWeight > LastWeight)
					{
						// Pruning also sorts the weights, which maintains the descending influence invariant.
						bNeedsPruning.store(true, std::memory_order_relaxed);
						return;
					}
					LastWeight = BoneWeight;
				}

				if (TotalWeight != MaxRawBoneWeight)
				{
					bNeedsPruning.store(true, std::memory_order_relaxed);
					return;
				}
			}

		});

	if (bNeedsPruning.load(std::memory_order_relaxed))
	{
		UE::AnimationCore::FBoneWeightsSettings Settings;
		Settings.SetMaxWeightCount(BoneInfluenceLimit);
		FSkeletalMeshOperations::PruneBoneWeights(InOutMutableMesh.GetMutable(), Settings);
	}
}


static TAutoConsoleVariable<int32> CVarMaxBonesPerSectionOverride(
	TEXT("r.SkeletalMesh.MaxBonesPerSectionOverride"),
	0,
	TEXT("If > 0, overrides the maximum unique bone count per section when partitioning polygon groups in the direct skeletal mesh builder (for testing section chunking)."),
	ECVF_Default);

// Groups together triangles that share the same bones into a single polygon group such that each
// of those groups don't exceed the maximum limits of unique bones within that group. Each of the
// new polygon groups created will point to the same material as the parent group it was split from.
static void GroupBoneClustersIntoPolygonGroups(FMutableMeshDescription &InOutMutableMesh)
{
	// The per-platform limit no longer splits sections, so the only limit left is what a section can address.
	const int32 MaxBonesOverride = CVarMaxBonesPerSectionOverride.GetValueOnAnyThread();
	const int32 MaxGPUSkinBones = MaxBonesOverride > 0
		? FMath::Min<int32>(MaxBonesOverride, FGPUBaseSkinVertexFactory::GHardwareMaxGPUSkinBones)
		: static_cast<int32>(FGPUBaseSkinVertexFactory::GHardwareMaxGPUSkinBones);

	// If there are fewer bones on the mesh than we can handle, then just bail immediately.
	FSkeletalMeshConstAttributes Attributes(InOutMutableMesh.Get());
	if (Attributes.GetNumBones() <= MaxGPUSkinBones)
	{
		return;
	}

	FSkeletalMeshOperations::PartitionByMaximumUniqueBoneIndexCount(InOutMutableMesh.GetMutable(), MaxGPUSkinBones);
}


static void PrepareMesh(
	FMutableMeshDescription &InOutMutableMesh,
	bool &bOutAllVerticesBoundToRoot,
	TArray<int32>& OutMeshBoneToRefSkelBoneIndexMap,
	const FString& InMeshPath,
	const FReferenceSkeleton& InRefSkeleton,
	const IMeshUtilities::MeshBuildOptions& InBuildOptions,
	const bool bInMorphNormalsNeedRebuilding
	)
{
	bool bMorphNormalsNeedRebuilding = false;
	EnsureMeshHasValidNormals(InOutMutableMesh, InMeshPath, InBuildOptions, bMorphNormalsNeedRebuilding);
	bMorphNormalsNeedRebuilding |= bInMorphNormalsNeedRebuilding;

	// If the base normals were broken in any way, we can't rely on the morph target normals being correct either at this point, since they are
	// deltas from the original normals, which have now been rebuilt.
	EnsureMorphsHaveValidNormals(InOutMutableMesh, InBuildOptions, bMorphNormalsNeedRebuilding);

	// Create a map of bone indices on the mesh, relative to indices on the ref skeleton. Each skin binding on the mesh uses the
	// bone attributes as their base, which may not match the ref skeleton (e.g. for reduced meshes that use sub-skeletons).
	FSkeletalMeshConstAttributes MeshAttributes(InOutMutableMesh.Get());
	FSkeletalMeshConstAttributes::FBoneNameAttributesConstRef BoneNames = MeshAttributes.GetBoneNames();
	if (!BoneNames.IsValid() || MeshAttributes.GetNumBones() == 0)
	{
		UE_LOGFMT(LogSkeletalMeshBuilder, Warning, "{MeshPath}: The mesh does not contain any bones. All the mesh vertices will be bound to the root bone.", InMeshPath);
		bOutAllVerticesBoundToRoot = true;
	}

	if (!bOutAllVerticesBoundToRoot)
	{
		ComputeBoneMapping(InOutMutableMesh.Get(), InMeshPath, InRefSkeleton, OutMeshBoneToRefSkelBoneIndexMap);

		// Ensure that all bone bindings refer to an existing bone.
		EnsureBoneWeightsAreValid(InOutMutableMesh, InMeshPath, InRefSkeleton, OutMeshBoneToRefSkelBoneIndexMap);
		
		// Ensure that bone weights are all under the bone influence limit. We don't need to pass in the asset path, since this is a normal
		// operation and not indicative of a broken asset.
		EnsureBoneWeightsAreNormalizedAndPruned(InOutMutableMesh, InBuildOptions);
		
		// Gather islands of triangles such that the total number of unique bones within each island is less than the project/platform limit
		GroupBoneClustersIntoPolygonGroups(InOutMutableMesh);
	}
}

struct FVertexInstancePointComparator
{
	FVertexInstancePointComparator(
		const FOverlappingThresholds& InThresholds,
		TVertexAttributesConstRef<FVector3f>& InVertexPositions,
		TVertexInstanceAttributesConstRef<FVector3f>& InVertexInstanceNormals,
		TVertexInstanceAttributesConstRef<FVector3f>& InVertexInstanceTangents,
		TVertexInstanceAttributesConstRef<float>& InVertexInstanceBinormalSigns,
		TVertexInstanceAttributesConstRef<FVector4f>& InVertexInstanceColors,
		TVertexInstanceAttributesConstRef<FVector2f>& InVertexInstanceUVs,
		TConstArrayView<FSkinWeightsVertexAttributesConstRef> InVertexSkinWeights
		) :
		Thresholds(InThresholds),
		VertexPositions(InVertexPositions),
		VertexInstanceNormals(InVertexInstanceNormals),
		VertexInstanceTangents(InVertexInstanceTangents),
		VertexInstanceBinormalSigns(InVertexInstanceBinormalSigns),
		VertexInstanceColors(InVertexInstanceColors),
		VertexInstanceUVs(InVertexInstanceUVs),
		VertexSkinWeights(InVertexSkinWeights)
	{
	}

	bool IsEqualVertex(FVertexID InVertexA, FVertexID InVertexB) const
	{
		if (!PointsEqual(VertexPositions.Get(InVertexA), VertexPositions.Get(InVertexB), Thresholds))
		{
			return false;
		}
		if (InVertexA == InVertexB)
		{
			return true;
		}

		// Two vertices in the same place can still be skinned differently, in which case they have to stay apart.
		// Morph targets are left out on purpose, as they are by the build from import data: comparing them costs a lookup
		// per morph target for every pair of corners. The vertex takes the deltas of the first of its corners.
		for (const FSkinWeightsVertexAttributesConstRef& SkinWeights : VertexSkinWeights)
		{
			const FVertexBoneWeightsConst BoneWeightsA = SkinWeights.Get(InVertexA);
			const FVertexBoneWeightsConst BoneWeightsB = SkinWeights.Get(InVertexB);
			if (BoneWeightsA.Num() != BoneWeightsB.Num())
			{
				return false;
			}
			for (int32 InfluenceIndex = 0; InfluenceIndex < BoneWeightsA.Num(); ++InfluenceIndex)
			{
				if (BoneWeightsA[InfluenceIndex] != BoneWeightsB[InfluenceIndex])
				{
					return false;
				}
			}
		}

		return true;
	}
	
	bool IsEqualVertexInstance(FVertexInstanceID InVertexInstanceA, FVertexInstanceID InVertexInstanceB) const
	{
		// We know that normals/tangents/binormals are valid at this point.
		const FVector3f& NormalA = VertexInstanceNormals[InVertexInstanceA];
		const FVector3f& NormalB = VertexInstanceNormals[InVertexInstanceB];
		if (!NormalsEqual(NormalA, NormalB, Thresholds))
		{
			return false;
		}
		
		const FVector3f& TangentA = VertexInstanceTangents[InVertexInstanceA];
		const FVector3f& TangentB = VertexInstanceTangents[InVertexInstanceB];
		if (!NormalsEqual(TangentA, TangentB, Thresholds))
		{
			return false;
		}

		const FVector3f BinormalA = (NormalA ^ TangentA) * VertexInstanceBinormalSigns[InVertexInstanceA];
		const FVector3f BinormalB = (NormalB ^ TangentB) * VertexInstanceBinormalSigns[InVertexInstanceB];
		if (!NormalsEqual(BinormalA, BinormalB, Thresholds))
		{
			return false;
		}
		
		if (VertexInstanceColors.IsValid())
		{
			const FVector4f& ColorA = VertexInstanceColors[InVertexInstanceA];
			const FVector4f& ColorB = VertexInstanceColors[InVertexInstanceB];
			if (!ColorA.Equals(ColorB))
			{
				return false;
			}
		}

		if (VertexInstanceUVs.IsValid())
		{
			for (int32 UVIndex = 0; UVIndex < VertexInstanceUVs.GetNumChannels(); ++UVIndex)
			{
				if (!UVsEqual(VertexInstanceUVs.Get(InVertexInstanceA, UVIndex), VertexInstanceUVs.Get(InVertexInstanceB, UVIndex), Thresholds))
				{
					return false;
				}
			}
		}

		return true;
	}

	const FOverlappingThresholds& Thresholds;
	TVertexAttributesConstRef<FVector3f>& VertexPositions;
	TVertexInstanceAttributesConstRef<FVector3f>& VertexInstanceNormals;
	TVertexInstanceAttributesConstRef<FVector3f>& VertexInstanceTangents;
	TVertexInstanceAttributesConstRef<float>& VertexInstanceBinormalSigns;
	TVertexInstanceAttributesConstRef<FVector4f>& VertexInstanceColors;
	TVertexInstanceAttributesConstRef<FVector2f>& VertexInstanceUVs;
	// The default skin weights and those of every skin weight profile. Empty if the mesh is bound to the root bone only.
	TConstArrayView<FSkinWeightsVertexAttributesConstRef> VertexSkinWeights;
};


template<typename T>
struct FCopyAttributeElement {};

template<>
struct FCopyAttributeElement<float>
{
	static constexpr int32 ComponentCount = 1;
	static void CopyElement(const float InValue, TArrayView<float> OutValue)
	{
		OutValue[0] = InValue;
	}
};

template<>
struct FCopyAttributeElement<FVector2f>
{
	static constexpr int32 ComponentCount = 2;
	static void CopyElement(const FVector2f& InValue, TArrayView<float> OutValue)
	{
		OutValue[0] = InValue.X;
		OutValue[1] = InValue.Y;
	}
};

template<>
struct FCopyAttributeElement<FVector3f>
{
	static constexpr int32 ComponentCount = 3;
	static void CopyElement(const FVector3f& InValue, TArrayView<float> OutValue)
	{
		OutValue[0] = InValue.X;
		OutValue[1] = InValue.Y;
		OutValue[2] = InValue.Z;
	}
};

template<>
struct FCopyAttributeElement<FVector4f>
{
	static constexpr int32 ComponentCount = 4;
	static void CopyElement(const FVector4f& InValue, TArrayView<float> OutValue)
	{
		OutValue[0] = InValue.X;
		OutValue[1] = InValue.Y;
		OutValue[2] = InValue.Z;
		OutValue[3] = InValue.W;
	}
};


template<typename T>
struct TVertexAttributeCopier
{
	TVertexAttributeCopier(
		FSkeletalMeshLODModel& InLODModel,
		TConstArrayView<int32> InVertexToWorkingMeshVertexMap,
		TArrayView<FName> InAttributeNames,
		TArrayView<ESkeletalMeshVertexAttributeDataType> InAttributeDataTypes
		) :
			Model(InLODModel),
			VertexToWorkingMeshVertexMap(InVertexToWorkingMeshVertexMap),
			AttributeNames(InAttributeNames),
			AttributeDataTypes(InAttributeDataTypes)
	{}

	void operator()(const FName InAttributeName, TVertexAttributesConstRef<T> InSrcAttribute)
	{
		if (FSkeletalMeshAttributes::IsReservedAttributeName(InAttributeName))
		{
			return;
		}

		// Only process attributes scheduled for rendering.
		const int32 AttributeIndex = AttributeNames.IndexOfByKey(InAttributeName);
		if (AttributeIndex == INDEX_NONE)
		{
			return;
		}

		FSkeletalMeshModelVertexAttribute& VertexAttribute = Model.VertexAttributes.Add(InAttributeName);

		VertexAttribute.DataType = AttributeDataTypes[AttributeIndex];
		VertexAttribute.ComponentCount = FCopyAttributeElement<T>::ComponentCount;
		VertexAttribute.Values.SetNumUninitialized(VertexToWorkingMeshVertexMap.Num() * VertexAttribute.ComponentCount);

		float* TargetValues = VertexAttribute.Values.GetData();
		for (int32 VertexIndex : VertexToWorkingMeshVertexMap)
		{
			FVertexID VertexID(VertexIndex);
			FCopyAttributeElement<T>::CopyElement(
				InSrcAttribute.Get(VertexID),
				TArrayView<float>(TargetValues, VertexAttribute.ComponentCount));
			TargetValues += VertexAttribute.ComponentCount;
		}
	}

	// Unhandled subtypes.
	void operator()(const FName, TVertexAttributesConstRef<TArrayAttribute<T>>) { }
	void operator()(const FName, TVertexAttributesConstRef<TArrayView<T>>) { }

private:
	FSkeletalMeshLODModel& Model;
	TConstArrayView<int32> VertexToWorkingMeshVertexMap;
	TArrayView<FName> AttributeNames;
	TArrayView<ESkeletalMeshVertexAttributeDataType> AttributeDataTypes;
};


}


namespace UE::SkeletalMeshBuilder
{

// Where the morph targets of a LOD come from when its render mesh is built.
enum class EMorphTargetSource : uint8
{
	// The morph targets of the mesh description were authored for the LOD.
	Authored,
	// The morph targets of the mesh description were carried over from the mesh that the LOD was reduced from.
	GeneratedByReduction,
	// The LOD gets no morph targets, whichever ones the mesh description has.
	None
};

} // namespace UE::SkeletalMeshBuilder

/**
 * A polygon group that no polygon uses gets no section. A mesh has one for each material that only its other LODs use, and
 * user section data and the LOD material map are both keyed by the sections that are left without those.
 */
static bool HasSection(const FMeshDescription& InMeshDescription, const FPolygonGroupID InPolygonGroupID)
{
	return InMeshDescription.GetNumPolygonGroupPolygons(InPolygonGroupID) > 0;
}

/** Where the material index of a section comes from. */
enum class ESectionMaterialSource : uint8
{
	/** The material that has the material slot name of the polygon group, which can be the same one for several polygon groups. */
	SlotName,

	/** The index of the polygon group among the polygon groups of the mesh, whatever its material slot name is. */
	PolygonGroupIndex,
};

/** How the sections of a built mesh get their original index, which user section data and the LOD material map are keyed by. */
enum class ESectionNumbering : uint8
{
	/** The index of the section among the sections of the source mesh, including the ones that a reduction left nothing of. */
	SourceMesh,

	/** The index of the section among the sections that the built mesh has. */
	BuiltMesh,
};

/** The polygon groups whose triangles make up one section of a mesh, and the material of that section. */
struct FSectionPolygonGroups
{
	int32 MaterialIndex = INDEX_NONE;
	TArray<FPolygonGroupID> PolygonGroupIDs;
};

/**
 * The sections of a mesh, in the order that they are built in, which is by material index.
 *
 * This gives the sections that the same mesh has when it is built from import data. User section data and the LOD material
 * map of existing assets are keyed by those, and the materials of the LODs above 0 were set up for them: the build from
 * import data only goes by material slot names for LOD 0, and by the index of the polygon group for the other LODs, which
 * the LOD material map then brings to the right material where it has to.
 */
static TArray<FSectionPolygonGroups> GetSectionPolygonGroups(
	const FMeshDescription& InMeshDescription,
	TConstArrayView<FSkeletalMaterial> InMaterials,
	const ESectionMaterialSource InMaterialSource)
{
	// The material index of each polygon group, which starts out as the index of the polygon group.
	TArray<int32> MaterialIndices;
	MaterialIndices.Reserve(InMeshDescription.PolygonGroups().Num());
	for (int32 PolygonGroupIndex = 0; PolygonGroupIndex < InMeshDescription.PolygonGroups().Num(); ++PolygonGroupIndex)
	{
		MaterialIndices.Add(PolygonGroupIndex);
	}

	if (InMaterialSource == ESectionMaterialSource::SlotName)
	{
		const FSkeletalMeshConstAttributes Attributes(InMeshDescription);
		TPolygonGroupAttributesConstRef<FName> MaterialSlotNames = Attributes.GetPolygonGroupMaterialSlotNames();

		// This follows FLODUtilities::AdjustImportDataFaceMaterialIndex. A slot name that no material has leaves its polygon
		// group at its own index, but when that happens before any slot name was found, none of the polygon groups go by name.
		TArray<int32> NamedMaterialIndices = MaterialIndices;
		bool bFoundMaterial = false;
		bool bAllResolved = true;
		int32 PolygonGroupIndex = 0;
		for (const FPolygonGroupID PolygonGroupID : InMeshDescription.PolygonGroups().GetElementIDs())
		{
			const FName MaterialSlotName = MaterialSlotNames.Get(PolygonGroupID);
			const int32 NamedMaterialIndex = InMaterials.IndexOfByPredicate([MaterialSlotName](const FSkeletalMaterial& Material)
				{
					return Material.ImportedMaterialSlotName == MaterialSlotName;
				});
			if (NamedMaterialIndex != INDEX_NONE)
			{
				NamedMaterialIndices[PolygonGroupIndex] = NamedMaterialIndex;
				bFoundMaterial = true;
			}
			if (!bFoundMaterial)
			{
				bAllResolved = false;
				break;
			}
			++PolygonGroupIndex;
		}

		if (bAllResolved)
		{
			MaterialIndices = MoveTemp(NamedMaterialIndices);
		}
	}

	// Polygon groups with the same material index are one section.
	TArray<FSectionPolygonGroups> Sections;
	Sections.Reserve(MaterialIndices.Num());
	TMap<int32, int32> MaterialIndexToSectionIndex;

	int32 PolygonGroupIndex = INDEX_NONE;
	for (const FPolygonGroupID PolygonGroupID : InMeshDescription.PolygonGroups().GetElementIDs())
	{
		++PolygonGroupIndex;
		if (!HasSection(InMeshDescription, PolygonGroupID))
		{
			continue;
		}

		const int32 MaterialIndex = MaterialIndices[PolygonGroupIndex];
		if (const int32* SectionIndex = MaterialIndexToSectionIndex.Find(MaterialIndex))
		{
			Sections[*SectionIndex].PolygonGroupIDs.Add(PolygonGroupID);
			continue;
		}
		MaterialIndexToSectionIndex.Add(MaterialIndex, Sections.Num());

		FSectionPolygonGroups& Section = Sections.AddDefaulted_GetRef();
		Section.MaterialIndex = MaterialIndex;
		Section.PolygonGroupIDs.Add(PolygonGroupID);
	}

	Sections.StableSort([](const FSectionPolygonGroups& A, const FSectionPolygonGroups& B)
		{
			return A.MaterialIndex < B.MaterialIndex;
		});

	return Sections;
}

/**
 * @param InSourceSections The sections of the mesh that InMeshDescription is, or was reduced from, as GetSectionPolygonGroups gives
 *   them. The sections of the built mesh take their material from this list. Leave empty for a mesh that was not reduced, to have
 *   its sections worked out from the LOD index.
 * @param InSectionNumbering Whether the sections take their original index from InSourceSections as well. A reduction can leave
 *   out whole sections, which changes the index of the ones after them, and the user section data of a LOD that was reduced in
 *   place has to stay with the same sections.
 */
static bool BuildSkeletalMesh(
	FSkeletalMeshLODModel& OutLODModel,
	TConstArrayView<FName> InMorphTargetNames,
	const FString& InMeshPath,
	const int32 InLODIndex, 
	const FMeshDescription& InMeshDescription,
	TConstArrayView<FSkeletalMaterial> InMaterials,
	const FReferenceSkeleton& InRefSkeleton,
	const TArray<FSkeletalMeshVertexAttributeInfo>& InAttributeInfos,
	const IMeshUtilities::MeshBuildOptions& InBuildOptions,
	TConstArrayView<FSectionPolygonGroups> InSourceSections = {},
	const ESectionNumbering InSectionNumbering = ESectionNumbering::SourceMesh,
	const UE::SkeletalMeshBuilder::EMorphTargetSource InMorphTargetSource = UE::SkeletalMeshBuilder::EMorphTargetSource::Authored,
	// Set for a mesh whose normals or tangents were already rebuilt by EnsureMeshHasValidNormals, without its morph target normals having followed.
	const bool bInMorphNormalsNeedRebuilding = false,
	TConstArrayView<FName> InBonesToRemove = {}
	)
{
	using namespace UE::SkeletalMeshBuilder;
	
	FMutableMeshDescription WorkingMesh(InMeshDescription);

	TArray<FSectionPolygonGroups> LocalSourceSections;
	if (InSourceSections.IsEmpty())
	{
		LocalSourceSections = GetSectionPolygonGroups(InMeshDescription, InMaterials, InLODIndex == 0 ? ESectionMaterialSource::SlotName : ESectionMaterialSource::PolygonGroupIndex);
		InSourceSections = LocalSourceSections;
	}

	// Preparing the mesh can renumber its polygon groups, by compacting it, and add new ones anywhere among them, but it keeps the
	// existing ones in order. So the sections are resolved here, while the polygon group IDs are still the ones the caller knows.
	// One entry for each polygon group that is left with polygons below, in the order of the polygon groups.
	TArray<int32> IncomingMaterialIndices;
	TArray<int32> OriginalDataSectionIndices;
	{
		TArray<int32> PolygonGroupIDToSourceSectionIndex;
		PolygonGroupIDToSourceSectionIndex.Init(INDEX_NONE, InMeshDescription.PolygonGroups().GetArraySize());
		for (int32 SourceSectionIndex = 0; SourceSectionIndex < InSourceSections.Num(); ++SourceSectionIndex)
		{
			for (const FPolygonGroupID PolygonGroupID : InSourceSections[SourceSectionIndex].PolygonGroupIDs)
			{
				if (PolygonGroupIDToSourceSectionIndex.IsValidIndex(PolygonGroupID.GetValue()))
				{
					PolygonGroupIDToSourceSectionIndex[PolygonGroupID.GetValue()] = SourceSectionIndex;
				}
			}
		}

		// The polygon group that the polygons of each source section go into, which is the first one of the section that this mesh has.
		TArray<FPolygonGroupID> SourceSectionPolygonGroupIDs;
		SourceSectionPolygonGroupIDs.Init(FPolygonGroupID(INDEX_NONE), InSourceSections.Num());

		int32 PolygonGroupIndex = INDEX_NONE;
		for (const FPolygonGroupID PolygonGroupID : InMeshDescription.PolygonGroups().GetElementIDs())
		{
			++PolygonGroupIndex;
			if (!HasSection(InMeshDescription, PolygonGroupID))
			{
				continue;
			}

			const int32 SourceSectionIndex = PolygonGroupIDToSourceSectionIndex[PolygonGroupID.GetValue()];
			if (SourceSectionIndex == INDEX_NONE)
			{
				// Not a polygon group of the source mesh, so it's a section of its own, after the ones of the source mesh.
				IncomingMaterialIndices.Add(PolygonGroupIndex);
				OriginalDataSectionIndices.Add(InSourceSections.Num() + PolygonGroupIndex);
				continue;
			}

			if (SourceSectionPolygonGroupIDs[SourceSectionIndex] == FPolygonGroupID(INDEX_NONE))
			{
				SourceSectionPolygonGroupIDs[SourceSectionIndex] = PolygonGroupID;
				IncomingMaterialIndices.Add(InSourceSections[SourceSectionIndex].MaterialIndex);
				OriginalDataSectionIndices.Add(SourceSectionIndex);
				continue;
			}

			// Leaves the polygon group without a section of its own.
			const TArray<FPolygonID> PolygonIDs(InMeshDescription.GetPolygonGroupPolygonIDs(PolygonGroupID));
			for (const FPolygonID PolygonID : PolygonIDs)
			{
				WorkingMesh.GetMutable().SetPolygonPolygonGroup(PolygonID, SourceSectionPolygonGroupIDs[SourceSectionIndex]);
			}
		}

		if (InSectionNumbering == ESectionNumbering::BuiltMesh)
		{
			TArray<int32> SortedSectionIndices = OriginalDataSectionIndices;
			SortedSectionIndices.Sort();
			for (int32& OriginalDataSectionIndex : OriginalDataSectionIndices)
			{
				OriginalDataSectionIndex = SortedSectionIndices.IndexOfByKey(OriginalDataSectionIndex);
			}
		}
	}

	bool bAllVerticesBoundToRoot = false;
	TArray<int32> MeshBoneToRefSkelBoneIndexMap;

	// Prepare the source mesh so that constrains on data validity, e.g. normals, tangents, bone indices, bone weights, such that no 
	// further validation is needed, and we can proceed with generating a working render mesh from it.
	PrepareMesh(WorkingMesh, bAllVerticesBoundToRoot, MeshBoneToRefSkelBoneIndexMap, InMeshPath, InRefSkeleton, InBuildOptions, bInMorphNormalsNeedRebuilding);

	// At this point, we lock the mesh to any further modification, for safety.
	WorkingMesh.Lock();
	FSkeletalMeshConstAttributes MeshAttributes(WorkingMesh.Get());

	TPolygonGroupAttributesConstRef<int32> PolygonGroupParents = MeshAttributes.GetPolygonGroupParents();
	
	TVertexAttributesConstRef<FVector3f> VertexPositions = MeshAttributes.GetVertexPositions();
	FSkinWeightsVertexAttributesConstRef VertexSkinWeights = MeshAttributes.GetVertexSkinWeights();
	
	TVertexInstanceAttributesConstRef<FVector3f> VertexInstanceNormals = MeshAttributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesConstRef<FVector3f> VertexInstanceTangents = MeshAttributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesConstRef<float> VertexInstanceBinormalSigns = MeshAttributes.GetVertexInstanceBinormalSigns();
	TVertexInstanceAttributesConstRef<FVector4f> VertexInstanceColors = MeshAttributes.GetVertexInstanceColors();
	TVertexInstanceAttributesConstRef<FVector2f> VertexInstanceUVs = MeshAttributes.GetVertexInstanceUVs();

	const int32 NumTextureCoords = VertexInstanceUVs.IsValid() ? FMath::Min<int32>(VertexInstanceUVs.GetNumChannels(), MAX_TEXCOORDS) : 0;

	// Collect all optional skin weight profiles
	constexpr bool bUserDefinedOnly = true;
	TArray<FSkinWeightsVertexAttributesConstRef> VertexAltSkinWeights;
	TArray<FName> UserDefinedProfiles = MeshAttributes.GetSkinWeightProfileNames(bUserDefinedOnly);
	for (FName ProfileName: UserDefinedProfiles)
	{
		VertexAltSkinWeights.Add(MeshAttributes.GetVertexSkinWeights(ProfileName));
	}

	// Collect morph targets declared on both the mesh description and USkeletalMesh::MorphTargetNames.
	TArray<FName> MorphTargetNames;
	if (InMorphTargetSource != EMorphTargetSource::None && !InMorphTargetNames.IsEmpty())
	{
		const TSet<FName> AllowedMorphTargetNames(InMorphTargetNames);
		MorphTargetNames = MeshAttributes.GetMorphTargetNames();
		MorphTargetNames.RemoveAll([&AllowedMorphTargetNames](const FName InName)
		{
			return !AllowedMorphTargetNames.Contains(InName);
		});
	}
	TArray<TVertexAttributesConstRef<FVector3f>> MorphTargetPositionDeltas;
	TArray<TVertexInstanceAttributesConstRef<FVector3f>> MorphTargetNormalDeltas;
	MorphTargetPositionDeltas.Reserve(MorphTargetNames.Num());
	MorphTargetNormalDeltas.Reserve(MorphTargetNames.Num());
	for (const FName MorphTargetName : MorphTargetNames)
	{
		MorphTargetPositionDeltas.Add(MeshAttributes.GetVertexMorphPositionDelta(MorphTargetName));
		MorphTargetNormalDeltas.Add(MeshAttributes.GetVertexInstanceMorphNormalDelta(MorphTargetName));
	}

	// Collect all the attribute names. We process the attributes as a post-process once all the vertices have been copied
	// and sections built. This is because there are limitations in how we can collect FMeshDescription attributes of
	// differing types.
	TArray<FName> VertexAttributeNames;
	TArray<ESkeletalMeshVertexAttributeDataType> VertexAttributeDataTypes;
	for (const FSkeletalMeshVertexAttributeInfo& AttributeInfo: InAttributeInfos)
	{
		if (AttributeInfo.EnabledForRender.GetValueForPlatform(*InBuildOptions.TargetPlatform->IniPlatformName()))
		{
			VertexAttributeNames.Add(AttributeInfo.Name);
			VertexAttributeDataTypes.Add(AttributeInfo.DataType);
		}
	}
	
	// Empty out the target LOD model to get it ready for new data.
	OutLODModel.Sections.Empty();
	OutLODModel.NumVertices = 0;
	OutLODModel.IndexBuffer.Empty();
	OutLODModel.WireframeIndexBuffer.Empty();

	OutLODModel.ActiveBoneIndices.Empty();
	OutLODModel.RequiredBones.Empty();
	OutLODModel.SkinWeightProfiles.Empty();
	OutLODModel.VertexAttributes.Empty();
	TMap<FName, FMorphTargetLODModel> PreviousMorphTargets = MoveTemp(OutLODModel.MorphTargets);
	OutLODModel.MorphTargets.Empty();

	OutLODModel.VertexToVertexInstanceMap.Empty();
	OutLODModel.MeshToImportVertexMap.Empty();
	OutLODModel.GetRawPointIndices().Empty();

	struct FSectionWorkData
	{
		FSkelMeshSection Section;

		FPolygonGroupID PolygonGroupID;
		FPolygonGroupID ParentPolygonGroupID;

		TArray<uint32> TriangleIndexes;

		// The polygon outline edges of the section, each one packed from the pair of section vertices that it connects, lowest
		// index first. Left empty if no polygon wireframe is built.
		TArray<uint64> WireframeEdges;

		TArray<int32> CompactBoneIndices;

		// Mappings to go from render vertices back to the mesh description vertices for this LOD.
		TArray<int32> VertexToMeshVertexInstanceMap;
		TArray<int32> VertexToMeshVertexMap;

		// Storage for custom skin weight profiles. Copied later on into the skin weight profiles on the
		// LOD model. The outer array matches the order in UserDefinedProfiles. 
		TArray<TArray<FRawSkinWeight>> SkinWeightProfileBindings;
	};

	const FMeshDescription& InputMesh = WorkingMesh.Get();

	// A mesh where each triangle is its own polygon has no outlines other than its triangle edges, which the triangle index
	// buffer already draws.
	const bool bBuildPolygonWireframe = InBuildOptions.bKeepPolygons && InputMesh.Polygons().Num() != InputMesh.Triangles().Num();

	// An edge is part of the polygon wireframe if it's a boundary edge, or if it separates triangles of different polygons,
	// as opposed to an edge internal to the triangulation of a polygon.
	const auto IsPolygonOutlineEdge = [&InputMesh](const FEdgeID InEdgeID)
	{
		TArrayView<const FTriangleID> ConnectedTriangleIDs = InputMesh.GetEdgeConnectedTriangleIDs(InEdgeID);
		if (ConnectedTriangleIDs.Num() == 1)
		{
			return true;
		}

		const FPolygonID PolygonID = InputMesh.GetTrianglePolygon(ConnectedTriangleIDs[0]);
		for (const FTriangleID ConnectedTriangleID : ConnectedTriangleIDs)
		{
			if (InputMesh.GetTrianglePolygon(ConnectedTriangleID) != PolygonID)
			{
				return true;
			}
		}
		return false;
	};

	// FIXME:
	// We use "wedge indexes" to look up into the overlapping vertex data, since that's how it's built.
	// Ideally this should just be a FVertexID -> FVertexID[] map, since it only tests positions, which would
	// be a more compact result as well.
	FOverlappingCorners OverlappingCorners;
	FStaticMeshOperations::FindOverlappingCorners(OverlappingCorners, WorkingMesh.Get(), InBuildOptions.OverlappingThresholds.ThresholdPosition);
	
	// The wedges are numbered as FindOverlappingCorners numbers them, by the triangles of each polygon in turn. That is not the
	// order of the triangle IDs once a polygon has more than one triangle, so each triangle is given its first wedge here.
	TArray<FVertexInstanceID> WedgeIndexToVertexInstanceMap;
	WedgeIndexToVertexInstanceMap.Reserve(InputMesh.Triangles().Num() * 3);
	TArray<int32> TriangleFirstWedgeIndices;
	TriangleFirstWedgeIndices.Init(INDEX_NONE, InputMesh.Triangles().GetArraySize());
	for (const FPolygonID PolygonID : InputMesh.Polygons().GetElementIDs())
	{
		TArrayView<const FTriangleID> TriangleIDs = InputMesh.GetPolygonTriangles(PolygonID);
		for (const FTriangleID& TriangleID : TriangleIDs)
		{
			TriangleFirstWedgeIndices[TriangleID.GetValue()] = WedgeIndexToVertexInstanceMap.Num();
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const FVertexInstanceID VertexInstanceID = InputMesh.GetTriangleVertexInstance(TriangleID, Corner);
				WedgeIndexToVertexInstanceMap.Add(VertexInstanceID);
			}
		}
	}

	TArray<FSkinWeightsVertexAttributesConstRef> ComparedSkinWeights;
	if (!bAllVerticesBoundToRoot)
	{
		ComparedSkinWeights.Reserve(VertexAltSkinWeights.Num() + 1);
		ComparedSkinWeights.Add(VertexSkinWeights);
		ComparedSkinWeights.Append(VertexAltSkinWeights);
	}

	FVertexInstancePointComparator PointComparator(
		InBuildOptions.OverlappingThresholds,
		VertexPositions,
		VertexInstanceNormals,
		VertexInstanceTangents,
		VertexInstanceBinormalSigns,
		VertexInstanceColors,
		VertexInstanceUVs,
		ComparedSkinWeights
		);
	
	const FPolygonGroupArray& PolygonGroups = InputMesh.PolygonGroups();

	TArray<FSectionWorkData> SectionWorkData;
	TArray<int32> SectionOrder;
	TArray<int32> SectionInverseOrder;

	OutLODModel.Sections.Empty(PolygonGroups.Num());
	SectionWorkData.Empty(PolygonGroups.Num());
	SectionOrder.Empty(PolygonGroups.Num());

	// Polygon group IDs can have gaps, where polygon groups were deleted, so triangles find their section through this map.
	TArray<int32> PolygonGroupIDToSectionIndex;
	PolygonGroupIDToSectionIndex.Init(INDEX_NONE, PolygonGroups.GetArraySize());

	int32 NumIncomingSections = 0;
	int32 PolygonGroupIndex = INDEX_NONE;

	for (const FPolygonGroupID PolygonGroupID : PolygonGroups.GetElementIDs())
	{
		++PolygonGroupIndex;
		if (!HasSection(InputMesh, PolygonGroupID))
		{
			continue;
		}

		const int32 SectionIndex = SectionWorkData.Num();
		FSectionWorkData& WorkData = SectionWorkData.AddDefaulted_GetRef();

		WorkData.SkinWeightProfileBindings.SetNum(UserDefinedProfiles.Num());

		
		// Simple linear map for the compact bones to map back to the ref skeleton bones. Every time we find a bone
		// that has not been used yet, we use the NextCompactBoneIndex to create a new entry for it in the CompactBoneIndices table.
		WorkData.CompactBoneIndices.SetNumUninitialized(InRefSkeleton.GetRawBoneNum());
		for (int32 BoneIndex = 0; BoneIndex < InRefSkeleton.GetRawBoneNum(); BoneIndex++)
		{
			WorkData.CompactBoneIndices[BoneIndex] = INDEX_NONE;
		}

		// Store the polygroup ID, since it may not be 1:1 with the SectionIndex due to potential gaps in the polygroup 
		// array, due to deletion, and polygon groups without a section. We use this to match up with the parent polygon
		// group id down below.
		WorkData.PolygonGroupID = PolygonGroupID;

		PolygonGroupIDToSectionIndex[WorkData.PolygonGroupID.GetValue()] = SectionIndex;

		// If the parent polygroup attribute is defined, it means that the mesh got split up to accommodate
		// maximum number of bones per section. A polygon group that was split off takes the index of its parent below.
		// The other ones are the polygon groups that the mesh came in with, still in the same order.
		const bool bIsSplitOff = PolygonGroupParents.IsValid() && PolygonGroupParents[WorkData.PolygonGroupID] != INDEX_NONE;
		if (!bIsSplitOff && ensure(OriginalDataSectionIndices.IsValidIndex(NumIncomingSections)))
		{
			WorkData.Section.MaterialIndex = IncomingMaterialIndices[NumIncomingSections];
			WorkData.Section.OriginalDataSectionIndex = OriginalDataSectionIndices[NumIncomingSections];
			++NumIncomingSections;
		}
		else
		{
			WorkData.Section.MaterialIndex = PolygonGroupIndex;
			WorkData.Section.OriginalDataSectionIndex = SectionIndex;
		}

		SectionOrder.Add(SectionIndex);
	}

	// Point the sections that were split off back to the originating section, to ensure that material assignment, etc is
	// followed. A split off polygon group can come before its parent, when it took the ID of a polygon group that was deleted.
	if (PolygonGroupParents.IsValid())
	{
		for (FSectionWorkData& WorkData : SectionWorkData)
		{
			const int32 ParentPolygonGroupID = PolygonGroupParents[WorkData.PolygonGroupID];
			if (PolygonGroupIDToSectionIndex.IsValidIndex(ParentPolygonGroupID) && PolygonGroupIDToSectionIndex[ParentPolygonGroupID] != INDEX_NONE)
			{
				// When the sections get re-ordered, the OriginalDataSectionIndex will stay the same, but
				// ChunkedParentSectionIndex will point to the new section index.
				const int32 ParentSectionIndex = PolygonGroupIDToSectionIndex[ParentPolygonGroupID];
				WorkData.Section.OriginalDataSectionIndex = SectionWorkData[ParentSectionIndex].Section.OriginalDataSectionIndex;

				// It has the material slot name of its parent, but a slot name that no material has falls back to the index of the
				// section, which is not that of its parent.
				WorkData.Section.MaterialIndex = SectionWorkData[ParentSectionIndex].Section.MaterialIndex;
				WorkData.Section.ChunkedParentSectionIndex = ParentSectionIndex;
			}
		}
	}

	// Order the sections by material index so that rendering can run through the same shader as much as possible
	// for consecutive drawcalls. The sections that were split off a section follow right after it.
	SectionOrder.StableSort([&SectionWorkData](const int32 A, const int32 B)
		{
			const FSkelMeshSection& SectionA = SectionWorkData[A].Section;
			const FSkelMeshSection& SectionB = SectionWorkData[B].Section;
			if (SectionA.MaterialIndex != SectionB.MaterialIndex)
			{
				return SectionA.MaterialIndex < SectionB.MaterialIndex;
			}

			const bool bIsSplitOffA = SectionA.ChunkedParentSectionIndex != INDEX_NONE;
			const bool bIsSplitOffB = SectionB.ChunkedParentSectionIndex != INDEX_NONE;
			const int32 OriginatingSectionA = bIsSplitOffA ? SectionA.ChunkedParentSectionIndex : A;
			const int32 OriginatingSectionB = bIsSplitOffB ? SectionB.ChunkedParentSectionIndex : B;
			if (OriginatingSectionA != OriginatingSectionB)
			{
				return OriginatingSectionA < OriginatingSectionB;
			}

			return !bIsSplitOffA && bIsSplitOffB;
		});
	
	// Create a mapping so that we can translate from the original section index to the ordered section index.
	SectionInverseOrder.SetNum(SectionWorkData.Num());
	int32 NewSectionIndex = 0;
	for (int32 OriginalSectionIndex: SectionOrder)
	{
		SectionInverseOrder[OriginalSectionIndex] = NewSectionIndex++;
	}
	
	// Which corners end up as one vertex is worked out ahead of the vertices themselves, so that the comparisons can be done
	// in parallel. A corner only ever shares a vertex with a corner that overlaps it or that has the same vertex instance, so
	// the corners are split into groups that are closed under both. Each group can then be welded on its own.
	const int32 NumWedges = WedgeIndexToVertexInstanceMap.Num();
	TArray<int32> WedgeGroupParents;
	WedgeGroupParents.SetNumUninitialized(NumWedges);
	for (int32 WedgeIndex = 0; WedgeIndex < NumWedges; ++WedgeIndex)
	{
		WedgeGroupParents[WedgeIndex] = WedgeIndex;
	}

	auto FindWedgeGroup = [&WedgeGroupParents](int32 InWedgeIndex)
	{
		while (WedgeGroupParents[InWedgeIndex] != InWedgeIndex)
		{
			WedgeGroupParents[InWedgeIndex] = WedgeGroupParents[WedgeGroupParents[InWedgeIndex]];
			InWedgeIndex = WedgeGroupParents[InWedgeIndex];
		}
		return InWedgeIndex;
	};

	auto MergeWedgeGroups = [&WedgeGroupParents, &FindWedgeGroup](const int32 InWedgeIndexA, const int32 InWedgeIndexB)
	{
		const int32 GroupA = FindWedgeGroup(InWedgeIndexA);
		const int32 GroupB = FindWedgeGroup(InWedgeIndexB);
		if (GroupA != GroupB)
		{
			WedgeGroupParents[FMath::Max(GroupA, GroupB)] = FMath::Min(GroupA, GroupB);
		}
	};

	{
		TArray<int32> VertexInstanceFirstWedgeIndices;
		VertexInstanceFirstWedgeIndices.Init(INDEX_NONE, InputMesh.VertexInstances().GetArraySize());

		// The overlapping corners are not always a partition: a corner can be listed with corners that it is not looked up
		// with. Every list is merged as a whole so that the groups are closed all the same.
		TSet<const TArray<int32>*> MergedOverlaps;
		for (int32 WedgeIndex = 0; WedgeIndex < NumWedges; ++WedgeIndex)
		{
			int32& FirstWedgeIndex = VertexInstanceFirstWedgeIndices[WedgeIndexToVertexInstanceMap[WedgeIndex].GetValue()];
			if (FirstWedgeIndex == INDEX_NONE)
			{
				FirstWedgeIndex = WedgeIndex;
			}
			else
			{
				MergeWedgeGroups(WedgeIndex, FirstWedgeIndex);
			}

			const TArray<int32>& OverlappingWedges = OverlappingCorners.FindIfOverlapping(WedgeIndex);
			if (!OverlappingWedges.IsEmpty())
			{
				bool bAlreadyMerged = false;
				MergedOverlaps.Add(&OverlappingWedges, &bAlreadyMerged);
				if (!bAlreadyMerged)
				{
					for (const int32 OverlappingWedgeIndex : OverlappingWedges)
					{
						MergeWedgeGroups(OverlappingWedges[0], OverlappingWedgeIndex);
					}
				}
				MergeWedgeGroups(WedgeIndex, OverlappingWedges[0]);
			}
		}
	}

	auto IsDegenerateTriangle = [&InputMesh, &VertexPositions, &Thresholds = InBuildOptions.OverlappingThresholds](const FTriangleID InTriangleID)
	{
		TArrayView<const FVertexInstanceID> VertexInstanceIDs = InputMesh.GetTriangleVertexInstances(InTriangleID);
		const FVector3f& Position0 = VertexPositions[InputMesh.GetVertexInstanceVertex(VertexInstanceIDs[0])];
		const FVector3f& Position1 = VertexPositions[InputMesh.GetVertexInstanceVertex(VertexInstanceIDs[1])];
		const FVector3f& Position2 = VertexPositions[InputMesh.GetVertexInstanceVertex(VertexInstanceIDs[2])];
		return PointsEqual(Position0, Position1, Thresholds)
			|| PointsEqual(Position0, Position2, Thresholds)
			|| PointsEqual(Position1, Position2, Thresholds);
	};

	// The corners of each group, in the order that the triangles are built in below, since which corners share a vertex
	// depends on the order that they are visited in. A corner is three times the ID of its triangle plus its corner of it.
	// The degenerate triangles are skipped over, as they are below.
	TArray<int32> WeldGroupStarts;
	TArray<int32> WeldGroupCorners;
	{
		TArray<int32> WedgeGroupIndices;
		WedgeGroupIndices.Init(INDEX_NONE, NumWedges);
		TArray<int32> BuiltCorners;
		TArray<int32> BuiltCornerGroupIndices;
		BuiltCorners.Reserve(NumWedges);
		BuiltCornerGroupIndices.Reserve(NumWedges);
		for (const FTriangleID TriangleID : InputMesh.Triangles().GetElementIDs())
		{
			if (IsDegenerateTriangle(TriangleID))
			{
				continue;
			}
			for (int32 CornerIndex = 0; CornerIndex < 3; ++CornerIndex)
			{
				const int32 WedgeIndex = TriangleFirstWedgeIndices[TriangleID.GetValue()] + CornerIndex;
				int32& GroupIndex = WedgeGroupIndices[FindWedgeGroup(WedgeIndex)];
				if (GroupIndex == INDEX_NONE)
				{
					GroupIndex = WeldGroupStarts.Add(0);
				}
				++WeldGroupStarts[GroupIndex];
				BuiltCorners.Add(TriangleID.GetValue() * 3 + CornerIndex);
				BuiltCornerGroupIndices.Add(GroupIndex);
			}
		}

		int32 NumGroupedCorners = 0;
		for (int32& GroupStart : WeldGroupStarts)
		{
			const int32 GroupSize = GroupStart;
			GroupStart = NumGroupedCorners;
			NumGroupedCorners += GroupSize;
		}
		TArray<int32> GroupFillIndices = WeldGroupStarts;
		WeldGroupStarts.Add(NumGroupedCorners);

		WeldGroupCorners.SetNumUninitialized(NumGroupedCorners);
		for (int32 Index = 0; Index < BuiltCorners.Num(); ++Index)
		{
			WeldGroupCorners[GroupFillIndices[BuiltCornerGroupIndices[Index]]++] = BuiltCorners[Index];
		}
	}

	// For each corner, the wedge of the corner whose vertex it uses. That is its own wedge if it gets a vertex of its own.
	TArray<int32> WedgeSourceWedgeIndices;
	WedgeSourceWedgeIndices.Init(INDEX_NONE, NumWedges);
	constexpr int32 MinWeldGroupsPerBatch = 256;
	ParallelFor(TEXT("SkeletalMeshBuilder.WeldCorners"), WeldGroupStarts.Num() - 1, MinWeldGroupsPerBatch,
		[&InputMesh, &OverlappingCorners, &PointComparator, &WeldGroupStarts, &WeldGroupCorners, &TriangleFirstWedgeIndices, &WedgeIndexToVertexInstanceMap, &PolygonGroupIDToSectionIndex, &WedgeSourceWedgeIndices](int32 InGroupIndex)
		{
			// The corners of the group that have a vertex of their own so far, by their section and vertex instance.
			TMap<uint64, int32, TInlineSetAllocator<16>> SourceWedgeIndices;

			const int32 GroupStart = WeldGroupStarts[InGroupIndex];
			for (const int32 Corner : MakeConstArrayView(WeldGroupCorners).Slice(GroupStart, WeldGroupStarts[InGroupIndex + 1] - GroupStart))
			{
				const FTriangleID TriangleID(Corner / 3);
				const int32 WedgeIndex = TriangleFirstWedgeIndices[TriangleID.GetValue()] + Corner % 3;
				const FVertexInstanceID VertexInstanceID = WedgeIndexToVertexInstanceMap[WedgeIndex];
				const uint64 SectionKey = static_cast<uint64>(PolygonGroupIDToSectionIndex[InputMesh.GetTrianglePolygonGroup(TriangleID).GetValue()]) << 32;

				const int32* SourceWedgeIndexPtr = SourceWedgeIndices.Find(SectionKey | static_cast<uint32>(VertexInstanceID.GetValue()));
				if (!SourceWedgeIndexPtr)
				{
					// Its vertex instance has no vertex yet, but one of the corners overlapping it can have one that matches.
					const FVertexID VertexID = InputMesh.GetVertexInstanceVertex(VertexInstanceID);
					for (const int32 DuplicateWedgeIndex : OverlappingCorners.FindIfOverlapping(WedgeIndex))
					{
						if (DuplicateWedgeIndex == WedgeIndex)
						{
							continue;
						}
						const FVertexInstanceID DuplicateVertexInstanceID = WedgeIndexToVertexInstanceMap[DuplicateWedgeIndex];
						const int32* CandidateWedgeIndexPtr = SourceWedgeIndices.Find(SectionKey | static_cast<uint32>(DuplicateVertexInstanceID.GetValue()));
						if (CandidateWedgeIndexPtr
							&& PointComparator.IsEqualVertex(VertexID, InputMesh.GetVertexInstanceVertex(DuplicateVertexInstanceID))
							&& PointComparator.IsEqualVertexInstance(VertexInstanceID, DuplicateVertexInstanceID))
						{
							SourceWedgeIndexPtr = CandidateWedgeIndexPtr;
							break;
						}
					}
				}

				if (SourceWedgeIndexPtr)
				{
					WedgeSourceWedgeIndices[WedgeIndex] = *SourceWedgeIndexPtr;
				}
				else
				{
					WedgeSourceWedgeIndices[WedgeIndex] = WedgeIndex;
					SourceWedgeIndices.Add(SectionKey | static_cast<uint32>(VertexInstanceID.GetValue()), WedgeIndex);
				}
			}
		});

	// The index, in its section, of the vertex of each corner that has a vertex of its own.
	TArray<int32> WedgeVertexIndices;
	WedgeVertexIndices.Init(INDEX_NONE, NumWedges);

	for (FTriangleID TriangleID: InputMesh.Triangles().GetElementIDs())
	{
		const int32 SectionIndex = PolygonGroupIDToSectionIndex[InputMesh.GetTrianglePolygonGroup(TriangleID).GetValue()];
		FSectionWorkData& WorkData = SectionWorkData[SectionIndex];

		TArrayView<const FVertexInstanceID> TriangleVertexInstanceIDs = WorkingMesh.Get().GetTriangleVertexInstances(TriangleID);
		FVertexID TriangleVertexIDs[3];
		FVector3f TriangleVertexPositions[3];

		for (int32 CornerIndex = 0; CornerIndex < 3; ++CornerIndex)
		{
			TriangleVertexIDs[CornerIndex] = WorkingMesh.Get().GetVertexInstanceVertex(TriangleVertexInstanceIDs[CornerIndex]);
			TriangleVertexPositions[CornerIndex] = VertexPositions[TriangleVertexIDs[CornerIndex]];
		}
		
		// Skip over degenerate triangles.
		if (PointsEqual(TriangleVertexPositions[0], TriangleVertexPositions[1], InBuildOptions.OverlappingThresholds)
			|| PointsEqual(TriangleVertexPositions[0], TriangleVertexPositions[2], InBuildOptions.OverlappingThresholds)
			|| PointsEqual(TriangleVertexPositions[1], TriangleVertexPositions[2], InBuildOptions.OverlappingThresholds))
		{
			continue;
		}
		
		for (int32 CornerIndex = 0; CornerIndex < 3; ++CornerIndex)
		{
			const int32 WedgeIndex = TriangleFirstWedgeIndices[TriangleID.GetValue()] + CornerIndex;
			const FVertexInstanceID VertexInstanceID = TriangleVertexInstanceIDs[CornerIndex];
			const FVertexID VertexID = TriangleVertexIDs[CornerIndex];
			
			const int32 SourceWedgeIndex = WedgeSourceWedgeIndices[WedgeIndex];
			if (SourceWedgeIndex == WedgeIndex)
			{
				WedgeVertexIndices[WedgeIndex] = WorkData.Section.SoftVertices.Num();
				WorkData.TriangleIndexes.Add(WorkData.Section.SoftVertices.Num());

				WorkData.VertexToMeshVertexInstanceMap.Add(VertexInstanceID);
				WorkData.VertexToMeshVertexMap.Add(VertexID);
				
				FSoftSkinVertex& SkinVertex = WorkData.Section.SoftVertices.AddDefaulted_GetRef();
				SkinVertex.Position = TriangleVertexPositions[CornerIndex];
				SkinVertex.TangentX = VertexInstanceTangents[VertexInstanceID];
				SkinVertex.TangentZ = VertexInstanceNormals[VertexInstanceID];
				SkinVertex.TangentY = (SkinVertex.TangentZ ^ SkinVertex.TangentX) * VertexInstanceBinormalSigns[VertexInstanceID];

				FMemory::Memzero(SkinVertex.UVs, sizeof(SkinVertex.UVs));

				for (int32 UVIndex = 0; UVIndex < NumTextureCoords; ++UVIndex)
				{
					SkinVertex.UVs[UVIndex] = VertexInstanceUVs.Get(VertexInstanceID, UVIndex);
				}

				if (VertexInstanceColors.IsValid())
				{
					constexpr bool bDoSRGBConversion = false;
					FLinearColor LinearColor(VertexInstanceColors[VertexInstanceID]);
					SkinVertex.Color = LinearColor.ToFColor(bDoSRGBConversion);
				}
				else
				{
					SkinVertex.Color = FColor::White;
				}

				FMemory::Memzero(SkinVertex.InfluenceBones, sizeof(SkinVertex.InfluenceBones));
				FMemory::Memzero(SkinVertex.InfluenceWeights, sizeof(SkinVertex.InfluenceWeights));
				
				if (bAllVerticesBoundToRoot)
				{
					SkinVertex.InfluenceWeights[0] = UE::AnimationCore::MaxRawBoneWeight;
					if (WorkData.Section.BoneMap.IsEmpty())
					{
						if (WorkData.CompactBoneIndices.IsValidIndex(0))
						{
							WorkData.CompactBoneIndices[0] = 0;
						}
						WorkData.Section.BoneMap.Add(0);
					}
					WorkData.Section.MaxBoneInfluences = 1;

					for (TArray<FRawSkinWeight>& VertexWeights: WorkData.SkinWeightProfileBindings)
					{
						// We use AddZeroed here to make sure the influence arrays are both zeroed out. Since they're regular
						// C-style arrays, this isn't a problem.
						FRawSkinWeight& Weights = VertexWeights.AddZeroed_GetRef();
						Weights.InfluenceWeights[0] = UE::AnimationCore::MaxRawBoneWeight;
					}
				}
				else
				{
					FVertexBoneWeightsConst BoneWeights = VertexSkinWeights.Get(VertexID);

					// This invariant should hold after EnsureBoneWeightsAreNormalizedAndPruned. At some point, when we start
					// bypassing the LOD model altogether, we can lift this restriction for proper unlimited weight support.
					check(BoneWeights.Num() <= MAX_TOTAL_INFLUENCES);

					// The bone weights are assumed to be sorted in order of decreasing influence. We need to first translate
					// from the mesh's internal bone structure to the ref skeleton. If there's not mapping for that index, then we
					// have a broken influence. We will delete that influence and collect reporting for the user later on.
					// Once we have the ref skeleton bone, we need to map that then to the compact indices that each section uses.
					// One glorious day we may be able to dispense with the compact mapping but today is not that day.
					auto ConvertWeights = [&WorkData, &MeshBoneToRefSkelBoneIndexMap, &MaxInfluenceCount=WorkData.Section.MaxBoneInfluences](auto InBoneWeights, uint16 InfluenceBones[], uint16 InfluenceWeights[])
					{
						int32 InfluenceIndex = 0;
						for (UE::AnimationCore::FBoneWeight BW: InBoneWeights)
						{
							// Get the bone index from the mesh, convert that to the ref skeleton's bone index and then
							// convert it to a compact index.
							FBoneIndexType MeshBoneIndex = BW.GetBoneIndex();
							int32 SkelBoneIndex = (MeshBoneToRefSkelBoneIndexMap.IsValidIndex(MeshBoneIndex) && MeshBoneToRefSkelBoneIndexMap[MeshBoneIndex] != INDEX_NONE)
								? MeshBoneToRefSkelBoneIndexMap[MeshBoneIndex]
								: 0;

							if (!WorkData.CompactBoneIndices.IsValidIndex(SkelBoneIndex))
							{
								continue;
							}

							if (WorkData.CompactBoneIndices[SkelBoneIndex] == INDEX_NONE)
							{
								WorkData.CompactBoneIndices[SkelBoneIndex] = WorkData.Section.BoneMap.Num();
								WorkData.Section.BoneMap.Add(static_cast<FBoneIndexType>(SkelBoneIndex));
							}

							InfluenceBones[InfluenceIndex] = WorkData.CompactBoneIndices[SkelBoneIndex];
							InfluenceWeights[InfluenceIndex] = BW.GetRawWeight();

							InfluenceIndex++;
						}

						MaxInfluenceCount = FMath::Max(MaxInfluenceCount, InfluenceIndex);
					};

					ConvertWeights(VertexSkinWeights.Get(VertexID), SkinVertex.InfluenceBones, SkinVertex.InfluenceWeights);
					
					for (int32 ProfileIndex = 0; ProfileIndex < UserDefinedProfiles.Num(); ++ProfileIndex)
					{
						TArray<FRawSkinWeight>& VertexWeights = WorkData.SkinWeightProfileBindings[ProfileIndex];
						FRawSkinWeight& SkinWeights = VertexWeights.AddZeroed_GetRef();

						ConvertWeights(VertexAltSkinWeights[ProfileIndex].Get(VertexID), SkinWeights.InfluenceBones, SkinWeights.InfluenceWeights);
					}
				}

				WorkData.Section.NumVertices++;
			}
			else
			{
				WorkData.TriangleIndexes.Add(WedgeVertexIndices[SourceWedgeIndex]);
			}
		}
		WorkData.Section.NumTriangles++;

		if (bBuildPolygonWireframe)
		{
			// Each edge of the triangle runs from the corner of the same index to the next corner. Triangles on either side
			// of an edge that ended up sharing section vertices give the same edge, which gets filtered out later on.
			TArrayView<const FEdgeID> TriangleEdgeIDs = InputMesh.GetTriangleEdges(TriangleID);
			TConstArrayView<uint32> CornerVertexIndexes = MakeConstArrayView(WorkData.TriangleIndexes).Right(3);
			for (int32 CornerIndex = 0; CornerIndex < 3; ++CornerIndex)
			{
				if (IsPolygonOutlineEdge(TriangleEdgeIDs[CornerIndex]))
				{
					const uint32 VertexIndexA = CornerVertexIndexes[CornerIndex];
					const uint32 VertexIndexB = CornerVertexIndexes[(CornerIndex + 1) % 3];
					WorkData.WireframeEdges.Add((static_cast<uint64>(FMath::Min(VertexIndexA, VertexIndexB)) << 32) | FMath::Max(VertexIndexA, VertexIndexB));
				}
			}
		}
	}

	OutLODModel.IndexBuffer.Reserve(InputMesh.Triangles().Num() * 3);

	TSet<FBoneIndexType> ActiveBoneIndexSet;

	for (int32 ProfileIndex = 0; ProfileIndex < UserDefinedProfiles.Num(); ++ProfileIndex)
	{
		OutLODModel.SkinWeightProfiles.Add(UserDefinedProfiles[ProfileIndex], {});
	}

	// If asked to optimize the index buffers, do that now, and reorder each section's vertices to match
	// first-use order in the optimized index buffer for pre-transform vertex cache locality (matching
	// legacy FMeshUtilities::BuildSkeletalModelFromChunks). We can safely optimize sections individually
	// since none of their vertex references overlap.
	if (InBuildOptions.bCacheOptimize)
	{
		ParallelFor(SectionWorkData.Num(), [&SectionWorkData](int32 InSectionIndex)
			{
				FSectionWorkData& WorkData = SectionWorkData[InSectionIndex];
				if (WorkData.TriangleIndexes.IsEmpty())
				{
					return;
				}

				BuildOptimizationThirdParty::CacheOptimizeIndexBuffer(WorkData.TriangleIndexes);

				const int32 NumSectionVertices = WorkData.Section.SoftVertices.Num();
				TArray<int32> OldToNew;
				OldToNew.Init(INDEX_NONE, NumSectionVertices);
				TArray<int32> NewToOld;
				NewToOld.Reserve(NumSectionVertices);

				for (uint32& VertexIndex : WorkData.TriangleIndexes)
				{
					const int32 OldIndex = static_cast<int32>(VertexIndex);
					int32 NewIndex = OldToNew[OldIndex];
					if (NewIndex == INDEX_NONE)
					{
						NewIndex = NewToOld.Add(OldIndex);
						OldToNew[OldIndex] = NewIndex;
					}
					VertexIndex = static_cast<uint32>(NewIndex);
				}

				// Preserve any unreferenced vertices at the tail so vertex counts remain unchanged.
				if (NewToOld.Num() < NumSectionVertices)
				{
					for (int32 OldIndex = 0; OldIndex < NumSectionVertices; ++OldIndex)
					{
						if (OldToNew[OldIndex] == INDEX_NONE)
						{
							OldToNew[OldIndex] = NewToOld.Add(OldIndex);
						}
					}
				}

				auto ReorderPerVertexArray = [&NewToOld](auto& InOutArray)
				{
					using ArrayType = std::remove_reference_t<decltype(InOutArray)>;
					ArrayType Reordered;
					Reordered.SetNumUninitialized(NewToOld.Num());
					for (int32 NewIndex = 0; NewIndex < NewToOld.Num(); ++NewIndex)
					{
						Reordered[NewIndex] = MoveTemp(InOutArray[NewToOld[NewIndex]]);
					}
					InOutArray = MoveTemp(Reordered);
				};

				ReorderPerVertexArray(WorkData.Section.SoftVertices);
				ReorderPerVertexArray(WorkData.VertexToMeshVertexInstanceMap);
				ReorderPerVertexArray(WorkData.VertexToMeshVertexMap);
				for (TArray<FRawSkinWeight>& ProfileBindings : WorkData.SkinWeightProfileBindings)
				{
					if (!ProfileBindings.IsEmpty())
					{
						ReorderPerVertexArray(ProfileBindings);
					}
				}

				for (uint64& WireframeEdge : WorkData.WireframeEdges)
				{
					const uint32 NewA = static_cast<uint32>(OldToNew[static_cast<uint32>(WireframeEdge >> 32)]);
					const uint32 NewB = static_cast<uint32>(OldToNew[static_cast<uint32>(WireframeEdge)]);
					WireframeEdge = (static_cast<uint64>(FMath::Min(NewA, NewB)) << 32) | FMath::Max(NewA, NewB);
				}
			});
	}

	// Convert the work data into actual section information and triangle index list.
	const TVertexInstanceAttributesConstRef<int32> SourceVertexInstanceIDs =
		WorkingMesh.Get().VertexInstanceAttributes().GetAttributesRef<int32>(SourceVertexInstanceIDAttributeName);
	const TVertexInstanceAttributesConstRef<int32> SourceVertexIDs =
		WorkingMesh.Get().VertexInstanceAttributes().GetAttributesRef<int32>(SourceVertexIDAttributeName);
	const bool bHasSourceElementIDMap = SourceVertexInstanceIDs.IsValid() && SourceVertexIDs.IsValid();

	TArray<int32> VertexToWorkingMeshVertexMap;
	if (bHasSourceElementIDMap && !VertexAttributeNames.IsEmpty())
	{
		int32 TotalSectionVertices = 0;
		for (const FSectionWorkData& WorkData : SectionWorkData)
		{
			TotalSectionVertices += WorkData.VertexToMeshVertexMap.Num();
		}
		VertexToWorkingMeshVertexMap.Reserve(TotalSectionVertices);
	}

	int32 BaseVertexIndex = 0;
	int32 BaseIndex = 0;
	TArray<int32> SectionBaseVertexIndices;
	SectionBaseVertexIndices.Init(0, SectionWorkData.Num());
	for (int32 OrderIndex = 0; OrderIndex < SectionWorkData.Num(); ++OrderIndex)
	{
		// Assmeble the sections in order of material index. We update the parent section indices as we go. 
		int32 OriginalSectionIndex = SectionOrder[OrderIndex];
		FSectionWorkData& WorkData = SectionWorkData[OriginalSectionIndex];

		FSkelMeshSection& Section = OutLODModel.Sections.Add_GetRef(MoveTemp(WorkData.Section));

		Section.BaseVertexIndex = BaseVertexIndex;
		Section.BaseIndex = BaseIndex;
		SectionBaseVertexIndices[OriginalSectionIndex] = BaseVertexIndex;

		// Vertices and skin weight profiles index into the bone map of the section, and every bone in it is used by one of them.
		Section.bUse16BitBoneIndex = Section.BoneMap.Num() > 256;

		if (Section.ChunkedParentSectionIndex != INDEX_NONE)
		{
			// Map the parent section indices to the new indices.
			Section.ChunkedParentSectionIndex = SectionInverseOrder[Section.ChunkedParentSectionIndex];
		} 

		for (int32 VertexIndex: WorkData.TriangleIndexes)
		{
			OutLODModel.IndexBuffer.Add(VertexIndex + BaseVertexIndex);
		}

		// Wireframe edges were remapped alongside SoftVertices during cache optimization above.
		if (!WorkData.WireframeEdges.IsEmpty())
		{
			Algo::Sort(WorkData.WireframeEdges);
			WorkData.WireframeEdges.SetNum(Algo::Unique(WorkData.WireframeEdges));

			Section.WireframeBaseIndex = OutLODModel.WireframeIndexBuffer.Num();
			Section.NumWireLines = WorkData.WireframeEdges.Num();

			OutLODModel.WireframeIndexBuffer.Reserve(OutLODModel.WireframeIndexBuffer.Num() + WorkData.WireframeEdges.Num() * 2);
			for (const uint64 WireframeEdge : WorkData.WireframeEdges)
			{
				OutLODModel.WireframeIndexBuffer.Add(static_cast<uint32>(WireframeEdge >> 32) + BaseVertexIndex);
				OutLODModel.WireframeIndexBuffer.Add(static_cast<uint32>(WireframeEdge) + BaseVertexIndex);
			}
		}

		// Append the skin weight profile data.
		for (int32 ProfileIndex = 0; ProfileIndex < UserDefinedProfiles.Num(); ++ProfileIndex)
		{
			FImportedSkinWeightProfileData& ProfileData = OutLODModel.SkinWeightProfiles[UserDefinedProfiles[ProfileIndex]];
			ProfileData.SkinWeights.Append(WorkData.SkinWeightProfileBindings[ProfileIndex]);
		}

		// Populate the maps that map back from the render vertices to the source model's mesh description whence they came.
		if (bHasSourceElementIDMap)
		{
			const int32 NumSectionVertices = WorkData.VertexToMeshVertexInstanceMap.Num();
			OutLODModel.VertexToVertexInstanceMap.Reserve(OutLODModel.VertexToVertexInstanceMap.Num() + NumSectionVertices);
			OutLODModel.MeshToImportVertexMap.Reserve(OutLODModel.MeshToImportVertexMap.Num() + NumSectionVertices);
			TArray<uint32>& RawPointIndices = OutLODModel.GetRawPointIndices();
			RawPointIndices.Reserve(RawPointIndices.Num() + NumSectionVertices);

			for (int32 SectionVertIndex = 0; SectionVertIndex < NumSectionVertices; ++SectionVertIndex)
			{
				const FVertexInstanceID WorkingVertexInstanceID(WorkData.VertexToMeshVertexInstanceMap[SectionVertIndex]);
				const int32 MappedVertexInstanceID = SourceVertexInstanceIDs[WorkingVertexInstanceID];
				const int32 MappedVertexID = SourceVertexIDs[WorkingVertexInstanceID];
				OutLODModel.VertexToVertexInstanceMap.Add(MappedVertexInstanceID);
				OutLODModel.MeshToImportVertexMap.Add(MappedVertexID);
				RawPointIndices.Add(static_cast<uint32>(MappedVertexID));
			}

			if (!VertexAttributeNames.IsEmpty())
			{
				VertexToWorkingMeshVertexMap.Append(WorkData.VertexToMeshVertexMap);
			}
		}
		else
		{
			OutLODModel.VertexToVertexInstanceMap.Append(WorkData.VertexToMeshVertexInstanceMap);
			OutLODModel.MeshToImportVertexMap.Append(WorkData.VertexToMeshVertexMap);
			TArray<uint32>& RawPointIndices = OutLODModel.GetRawPointIndices();
			RawPointIndices.Reserve(RawPointIndices.Num() + WorkData.VertexToMeshVertexMap.Num());
			for (const int32 SourceVertexIndex : WorkData.VertexToMeshVertexMap)
			{
				RawPointIndices.Add(static_cast<uint32>(SourceVertexIndex));
			}
		}
		
		BaseVertexIndex += Section.SoftVertices.Num();
		BaseIndex = OutLODModel.IndexBuffer.Num();

		ActiveBoneIndexSet.Append(Section.BoneMap);
	}

	// Populate per-section overlapping vertex maps so runtime GPU tangent recomputation (bRecomputeTangent) can
	// merge vertices split at UV/normal seams, matching the legacy MeshUtilities build.
	{
		int32 MaxSectionVertices = 0;
		for (const FSkelMeshSection& Section : OutLODModel.Sections)
		{
			MaxSectionVertices = FMath::Max(MaxSectionVertices, Section.SoftVertices.Num());
		}

		TArray<FIndexAndZ> VertIndexAndZ;
		VertIndexAndZ.Reserve(MaxSectionVertices);

		for (FSkelMeshSection& CurSection : OutLODModel.Sections)
		{
			CurSection.OverlappingVertices.Reset();
			const int32 NumSoftVertices = CurSection.SoftVertices.Num();
			if (NumSoftVertices <= 1)
			{
				continue;
			}

			VertIndexAndZ.Reset();
			for (int32 VertIndex = 0; VertIndex < NumSoftVertices; ++VertIndex)
			{
				VertIndexAndZ.Emplace(VertIndex, CurSection.SoftVertices[VertIndex].Position);
			}
			VertIndexAndZ.Sort(FCompareIndexAndZ());

			for (int32 i = 0; i < VertIndexAndZ.Num(); ++i)
			{
				const int32 SrcVertIndex = VertIndexAndZ[i].Index;
				const float Z = VertIndexAndZ[i].Z;
				const FVector3f& SrcPos = CurSection.SoftVertices[SrcVertIndex].Position;

				for (int32 j = i + 1; j < VertIndexAndZ.Num(); ++j)
				{
					if (FMath::Abs(VertIndexAndZ[j].Z - Z) > THRESH_POINTS_ARE_SAME)
					{
						break;
					}

					const int32 IterVertIndex = VertIndexAndZ[j].Index;
					if (PointsEqual(SrcPos, CurSection.SoftVertices[IterVertIndex].Position))
					{
						CurSection.OverlappingVertices.FindOrAdd(SrcVertIndex).Add(IterVertIndex);
						CurSection.OverlappingVertices.FindOrAdd(IterVertIndex).Add(SrcVertIndex);
					}
				}
			}
		}
	}

	// Ensure parent bones exist and are sorted in ActiveBoneIndices, matching legacy MeshUtilities::BuildSkeletalMesh.
	OutLODModel.ActiveBoneIndices = ActiveBoneIndexSet.Array();
	InRefSkeleton.EnsureParentsExistAndSort(OutLODModel.ActiveBoneIndices);

	// Match USkeletalMesh::CalculateRequiredBones: RequiredBones contains all reference-skeleton bones except those
	// explicitly removed (and their descendants) for this LOD, ensuring all ActiveBoneIndices and their parents are included.
	if (InBonesToRemove.IsEmpty())
	{
		USkeletalMesh::CalculateRequiredBones(OutLODModel, InRefSkeleton, nullptr);
	}
	else
	{
		TMap<FBoneIndexType, FBoneIndexType> RemovedBoneMap;
		const int32 NumRawBones = InRefSkeleton.GetRawBoneNum();
		for (const FName RemovedBoneName : InBonesToRemove)
		{
			const int32 RemovedBoneIndex = InRefSkeleton.FindRawBoneIndex(RemovedBoneName);
			if (RemovedBoneIndex != INDEX_NONE && RemovedBoneIndex != 0)
			{
				RemovedBoneMap.Add(static_cast<FBoneIndexType>(RemovedBoneIndex), 0);
			}
		}
		// Any bone whose parent is removed is also removed.
		for (int32 BoneIndex = 1; BoneIndex < NumRawBones; ++BoneIndex)
		{
			const int32 ParentIndex = InRefSkeleton.GetParentIndex(BoneIndex);
			if (ParentIndex != INDEX_NONE && RemovedBoneMap.Contains(static_cast<FBoneIndexType>(ParentIndex)))
			{
				RemovedBoneMap.Add(static_cast<FBoneIndexType>(BoneIndex), 0);
			}
		}
		USkeletalMesh::CalculateRequiredBones(OutLODModel, InRefSkeleton, &RemovedBoneMap);
	}
	// Guarantee every active bone (and its parents) is present in RequiredBones.
	for (const FBoneIndexType ActiveBone : OutLODModel.ActiveBoneIndices)
	{
		OutLODModel.RequiredBones.AddUnique(ActiveBone);
	}
	InRefSkeleton.EnsureParentsExistAndSort(OutLODModel.RequiredBones);

	OutLODModel.NumVertices = BaseVertexIndex;
	OutLODModel.MaxImportVertex = INDEX_NONE;
	for (const int32 ImportVertexIndex : OutLODModel.MeshToImportVertexMap)
	{
		OutLODModel.MaxImportVertex = FMath::Max(OutLODModel.MaxImportVertex, ImportVertexIndex);
	}

	// Rendering requires at least one set of texture coordinates defined, even if they're all zeroes.
	OutLODModel.NumTexCoords = FMath::Max(1, NumTextureCoords);

	// Populate per-LOD morph target models in parallel into an indexed array, then move non-empty entries into OutLODModel.MorphTargets.
	if (!MorphTargetNames.IsEmpty())
	{
		const bool bMorphTargetsGeneratedByReduction = InMorphTargetSource == EMorphTargetSource::GeneratedByReduction;
		TArray<FMorphTargetLODModel> BuiltMorphModels;
		BuiltMorphModels.SetNum(MorphTargetNames.Num());

		constexpr int32 MinMorphTargetsPerBatch = 1;
		ParallelFor(TEXT("SkeletalMeshBuilder.PopulateMorphTargets"), MorphTargetNames.Num(), MinMorphTargetsPerBatch,
			[&MorphTargetPositionDeltas, &MorphTargetNormalDeltas, &SectionWorkData, &SectionBaseVertexIndices, &OutLODModel, &BuiltMorphModels, bMorphTargetsGeneratedByReduction, PositionThreshold = InBuildOptions.OverlappingThresholds.MorphThresholdPosition](int32 InMorphIndex)
			{
				const TVertexAttributesConstRef<FVector3f>& PositionDeltas = MorphTargetPositionDeltas[InMorphIndex];
				const TVertexInstanceAttributesConstRef<FVector3f>& NormalDeltas = MorphTargetNormalDeltas[InMorphIndex];
				if (!PositionDeltas.IsValid())
				{
					return;
				}
				const bool bHasNormalDeltas = NormalDeltas.IsValid();

				TArray<FMorphTargetDelta> MorphDeltas;
				MorphDeltas.Reserve(OutLODModel.NumVertices);
				for (int32 SectionIndex = 0; SectionIndex < SectionWorkData.Num(); ++SectionIndex)
				{
					const FSectionWorkData& WorkData = SectionWorkData[SectionIndex];
					for (int32 VertexIndex = 0; VertexIndex < WorkData.VertexToMeshVertexMap.Num(); ++VertexIndex)
					{
						FMorphTargetDelta& Delta = MorphDeltas.AddDefaulted_GetRef();
						Delta.PositionDelta = PositionDeltas[FVertexID(WorkData.VertexToMeshVertexMap[VertexIndex])];
						Delta.TangentZDelta = bHasNormalDeltas
							? NormalDeltas[FVertexInstanceID(WorkData.VertexToMeshVertexInstanceMap[VertexIndex])]
							: FVector3f::ZeroVector;
						Delta.SourceIdx = SectionBaseVertexIndices[SectionIndex] + VertexIndex;
					}
				}

				constexpr bool bCompareNormal = true;
				BuiltMorphModels[InMorphIndex].PopulateDeltas(MorphDeltas, OutLODModel.Sections, bCompareNormal, bMorphTargetsGeneratedByReduction, PositionThreshold);
			});

		OutLODModel.MorphTargets.Reserve(MorphTargetNames.Num());
		for (int32 MorphIndex = 0; MorphIndex < MorphTargetNames.Num(); ++MorphIndex)
		{
			FMorphTargetLODModel& BuiltModel = BuiltMorphModels[MorphIndex];
			const FName MorphName = MorphTargetNames[MorphIndex];
			if (!bMorphTargetsGeneratedByReduction)
			{
				if (const FMorphTargetLODModel* PreviousModel = PreviousMorphTargets.Find(MorphName))
				{
					BuiltModel.SourceFilename = PreviousModel->SourceFilename;
				}
			}
			if (!BuiltModel.Vertices.IsEmpty() || !BuiltModel.SourceFilename.IsEmpty())
			{
				OutLODModel.MorphTargets.Add(MorphName, MoveTemp(BuiltModel));
			}
		}
	}

	// Copy vertex attribute data over (using working-mesh vertex IDs, since WorkingMesh may have been compacted or reduced).
	// TBD: Only doing float attributes for now. Future support to be added.
	const TConstArrayView<int32> VertexAttrSourceMap = bHasSourceElementIDMap
		? MakeConstArrayView(VertexToWorkingMeshVertexMap)
		: MakeConstArrayView(OutLODModel.MeshToImportVertexMap);
	WorkingMesh.Get().VertexAttributes().ForEachByType<float>(TVertexAttributeCopier<float>(OutLODModel, VertexAttrSourceMap, VertexAttributeNames, VertexAttributeDataTypes));
	// WorkingMesh.Get().VertexAttributes().ForEachByType<FVector2f>(TVertexAttributeCopier<FVector2f>(OutLODModel, VertexAttributeNames, VertexAttributeDataTypes));
	// WorkingMesh.Get().VertexAttributes().ForEachByType<FVector3f>(TVertexAttributeCopier<FVector3f>(OutLODModel, VertexAttributeNames, VertexAttributeDataTypes));
	// WorkingMesh.Get().VertexAttributes().ForEachByType<FVector4f>(TVertexAttributeCopier<FVector4f>(OutLODModel, VertexAttributeNames, VertexAttributeDataTypes));
	
	return true;
}





static void BuildNaniteFallbackMeshDescription(
	const USkeletalMesh* InSkeletalMesh,
	const Nanite::IBuilderModule::FOutputMeshData& InMeshData,
	FMeshDescription& OutMesh,
	const FSkeletalMeshUnifiedBoneIndices& UnifiedBoneIndices
)
{
	using UE::AnimationCore::FBoneWeights;

	OutMesh.Empty();

	FSkeletalMeshAttributes Attributes(OutMesh);
	Attributes.Register();

	const TArray<FSkinWeightProfileInfo>& SkinWeightProfiles = InSkeletalMesh->GetSkinWeightProfiles();
	for (const FSkinWeightProfileInfo& SkinWeightProfileInfo : SkinWeightProfiles)
	{
		Attributes.RegisterSkinWeightAttribute(SkinWeightProfileInfo.Name);
	}

	const FReferenceSkeleton& RefSkeleton = InSkeletalMesh->GetRefSkeleton();
	const int NumBones = RefSkeleton.GetRawBoneNum();

	const int32 NumVertices = InMeshData.Vertices.Position.Num();
	const int32 NumUVChannels = InMeshData.Vertices.UVs.Num();
	const int32 NumTriangles = InMeshData.TriangleIndices.Num() / 3;
	const int32 NumPolyGroups = InMeshData.Sections.Num();

	OutMesh.ReserveNewVertices(NumVertices);
	OutMesh.ReserveNewVertexInstances(NumVertices);
	OutMesh.ReserveNewTriangles(NumTriangles);
	OutMesh.ReserveNewPolygonGroups(NumPolyGroups);

	OutMesh.SetNumUVChannels(NumUVChannels);
	OutMesh.VertexInstanceAttributes().SetAttributeChannelCount(MeshAttribute::VertexInstance::TextureCoordinate, NumUVChannels);
	for (int32 UVChannelIndex = 0; UVChannelIndex < NumUVChannels; ++UVChannelIndex)
	{
		OutMesh.ReserveNewUVs(NumVertices, UVChannelIndex);
	}

	Attributes.ReserveNewBones(NumBones);

	TVertexAttributesRef<FVector3f> VertexPositions = Attributes.GetVertexPositions();
	FSkinWeightsVertexAttributesRef VertexSkinWeights = Attributes.GetVertexSkinWeights();

	TVertexInstanceAttributesRef<FVector3f> VertexInstanceNormals = Attributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesRef<FVector3f> VertexInstanceTangents = Attributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesRef<float> VertexInstanceBinormalSigns = Attributes.GetVertexInstanceBinormalSigns();
	TVertexInstanceAttributesRef<FVector4f> VertexInstanceColors = Attributes.GetVertexInstanceColors();
	TVertexInstanceAttributesRef<FVector2f> VertexInstanceUVs = Attributes.GetVertexInstanceUVs();

	TPolygonGroupAttributesRef<FName> PolygonGroupMaterialSlotNames = Attributes.GetPolygonGroupMaterialSlotNames();

	FSkeletalMeshAttributes::FBoneNameAttributesRef BoneNames = Attributes.GetBoneNames();
	FSkeletalMeshAttributes::FBoneParentIndexAttributesRef BoneParentIndices = Attributes.GetBoneParentIndices();
	FSkeletalMeshAttributes::FBonePoseAttributesRef BonePoses = Attributes.GetBonePoses();

	for (int32 InVertIndex = 0; InVertIndex < NumVertices; ++InVertIndex)
	{
		const FVertexID VertexID(InVertIndex);
		const FVertexInstanceID VertexInstanceID(InVertIndex);

		// TODO: Deduplicate vertex positions?
		OutMesh.CreateVertexWithID(VertexID);
		OutMesh.CreateVertexInstanceWithID(VertexInstanceID, VertexID);

		FVector3f Position = InMeshData.Vertices.Position[InVertIndex];
		FVector3f TangentX = InMeshData.Vertices.TangentX[InVertIndex];
		FVector3f TangentY = InMeshData.Vertices.TangentY[InVertIndex];
		FVector3f TangentZ = InMeshData.Vertices.TangentZ[InVertIndex];

		const uint32 NumBoneInfluences = InMeshData.Vertices.BoneIndices.Num();
		check(NumBoneInfluences == InMeshData.Vertices.BoneWeights.Num() && NumBoneInfluences <= MAX_TOTAL_INFLUENCES);
		
		const float BinormalSign = GetBasisDeterminantSign(FVector(TangentX), FVector(TangentY), FVector(TangentZ));
		const FColor Color = InMeshData.Vertices.Color.IsValidIndex(InVertIndex) ?
			InMeshData.Vertices.Color[InVertIndex] : FColor::White;

		VertexPositions.Set(VertexID, Position);
		VertexInstanceNormals.Set(VertexInstanceID, TangentZ);
		VertexInstanceTangents.Set(VertexInstanceID, TangentX);
		VertexInstanceBinormalSigns.Set(VertexInstanceID, BinormalSign);
		VertexInstanceColors.Set(VertexInstanceID, FVector4f(Color.ReinterpretAsLinear()));

		for (int32 UVChannelIndex = 0; UVChannelIndex < NumUVChannels; ++UVChannelIndex)
		{
			const FVector2f UV = InMeshData.Vertices.UVs[UVChannelIndex][InVertIndex];
			VertexInstanceUVs.Set(VertexInstanceID, UVChannelIndex, UV);
		}


		FBoneIndexType InfluenceBones[MAX_TOTAL_INFLUENCES] = {};
		uint16 InfluenceWeights[MAX_TOTAL_INFLUENCES] = {};

		for (uint32 InfluenceIndex = 0; InfluenceIndex < NumBoneInfluences; ++InfluenceIndex)
		{
			const TArray<uint16>& BoneIndices = InMeshData.Vertices.BoneIndices[InfluenceIndex];
			const TArray<uint16>& BoneWeights = InMeshData.Vertices.BoneWeights[InfluenceIndex];

			uint16 BoneIndex = BoneIndices[InVertIndex];

			if (UnifiedBoneIndices.IsValid())
			{
				// Input vertices are in unified bone space, but the fallback path expects bones
				// in skeleton space which it will then remap to unified in its subsequent build step.
				BoneIndex = UnifiedBoneIndices.GetUnifiedToSkeletonIndex(BoneIndex);
			}

			InfluenceBones[InfluenceIndex] = BoneIndex;
			InfluenceWeights[InfluenceIndex] = BoneWeights[InVertIndex];
		}

		VertexSkinWeights.Set(VertexID, FBoneWeights::Create(InfluenceBones, InfluenceWeights));
	}

	const TArray<FSkeletalMaterial>& Materials = InSkeletalMesh->GetMaterials();
	for (const Nanite::FMeshDataSection& Section : InMeshData.Sections)
	{
		const FPolygonGroupID PolygonGroupID = OutMesh.CreatePolygonGroup();
		const FName MaterialSlotName = Materials.IsValidIndex(Section.MaterialIndex) ?
			Materials[Section.MaterialIndex].ImportedMaterialSlotName : NAME_None;
		PolygonGroupMaterialSlotNames.Set(PolygonGroupID, MaterialSlotName);

		for (uint32 TriIndex = 0; TriIndex < Section.NumTriangles; ++TriIndex)
		{
			const FVertexInstanceID TriVertInstanceIDs[] = {
				FVertexInstanceID(InMeshData.TriangleIndices[Section.FirstIndex + TriIndex * 3 + 0]),
				FVertexInstanceID(InMeshData.TriangleIndices[Section.FirstIndex + TriIndex * 3 + 1]),
				FVertexInstanceID(InMeshData.TriangleIndices[Section.FirstIndex + TriIndex * 3 + 2])
			};

			OutMesh.CreateTriangle(PolygonGroupID, MakeConstArrayView(TriVertInstanceIDs, 3));
		}
	}

	// Set Bone Attributes
	for (int Index = 0; Index < NumBones; ++Index)
	{
		const FMeshBoneInfo& BoneInfo = RefSkeleton.GetRawRefBoneInfo()[Index];
		const FTransform& BoneTransform = RefSkeleton.GetRawRefBonePose()[Index];

		const FBoneID BoneID = Attributes.CreateBone();

		BoneNames.Set(BoneID, BoneInfo.Name);
		BoneParentIndices.Set(BoneID, BoneInfo.ParentIndex);
		BonePoses.Set(BoneID, BoneTransform);
	}
}

// For Nanite fallbacks, it's possible that all triangles of a given mesh section were simplified out. Add empty mesh
// sections for any unrepresented materials.
static void AddEmptySectionsForMissingNaniteFallbackMaterials(FSkeletalMeshLODModel& LODModel, const Nanite::FMeshDataSectionArray& NaniteFallbackMeshSections)
{
	for (const Nanite::FMeshDataSection& FallbackSection : NaniteFallbackMeshSections)
	{
		int32 MaxOriginalDataSectionIndex = -1;
		if (LODModel.Sections.FindByPredicate(
			[&MaxOriginalDataSectionIndex, &FallbackSection](const FSkelMeshSection& Section)
			{
				MaxOriginalDataSectionIndex = FMath::Max(MaxOriginalDataSectionIndex, Section.OriginalDataSectionIndex);
				return Section.MaterialIndex == FallbackSection.MaterialIndex;
			}) == nullptr)
		{
			// Add an empty mesh section for this material
			FSkelMeshSection& NewSection = LODModel.Sections.Emplace_GetRef();

			NewSection.MaterialIndex				= FallbackSection.MaterialIndex;
			NewSection.BaseIndex					= 0;
			NewSection.NumTriangles					= 0;
			NewSection.BaseVertexIndex				= 0;
			NewSection.NumVertices					= 0;
			NewSection.MaxBoneInfluences			= 0;
			NewSection.bDisabled 					= true;
			NewSection.bCastShadow					= EnumHasAnyFlags(FallbackSection.Flags, Nanite::EMeshDataSectionFlags::CastShadow);
			NewSection.bVisibleInRayTracing			= EnumHasAnyFlags(FallbackSection.Flags, Nanite::EMeshDataSectionFlags::VisibleInRayTracing);
			NewSection.OriginalDataSectionIndex		= MaxOriginalDataSectionIndex + 1;
			NewSection.ChunkedParentSectionIndex	= INDEX_NONE;
			NewSection.CorrespondClothAssetIndex	= INDEX_NONE;
		}
	}
}

namespace SkeletalMeshBuilderPrivate
{

/** The triangles of a mesh that deformers can move through the Nanite deformation atlas. */
enum class ENaniteDeformingTriangles : uint8
{
	/** Those with a vertex a morph target moves. */
	Morphed,
	/** Every triangle: the mesh supports deformers whose deltas are only known at runtime. */
	All
};

/** What the triangles of a mesh cover in a UV channel, for the Nanite deformation atlas (TestNaniteDeformationUVs). */
struct FNaniteDeformationUVTest
{
	/** Texels of the test grid covered by a deforming triangle. */
	int32 NumDeformingTexels = 0;
	/** Of those, the texels another triangle covers as well. */
	int32 NumOverlappedTexels = 0;
	int32 NumDeformingTriangles = 0;
	/** Deforming triangles with an area on the mesh and none in the UV channel: nothing of the atlas is theirs. */
	int32 NumUnmappedTriangles = 0;
	bool bHasDeformingTriangles = false;
	/** No UV of the mesh is outside 0-1. */
	bool bInRange = true;

	/**
	 * The atlas holds one delta per texel and every vertex of the mesh samples it: a channel works when no triangle shares texels with a
	 * deforming one and no vertex is outside the tile. A thousandth of the texels may overlap, for the slivers of an authored unwrap.
	 */
	bool IsUnique() const
	{
		return !bHasDeformingTriangles
			|| (bInRange
				&& NumDeformingTexels > 0
				&& int64(NumOverlappedTexels) * 1000 <= int64(NumDeformingTexels)
				&& int64(NumUnmappedTriangles) * 1000 <= int64(NumDeformingTriangles));
	}
};

/** Rasterizes the triangles of the mesh over a UV channel to find the texels more than one of them covers. */
static FNaniteDeformationUVTest TestNaniteDeformationUVs(const FMeshDescription& MeshDescription, int32 UVChannel, ENaniteDeformingTriangles DeformingTriangles)
{
	// Three times the default tile size of the atlas: the centers of its texels are among those of the grid
	constexpr int32 GridSize = 1536;
	constexpr uint8 TexelCovered = 1;
	constexpr uint8 TexelCoveredAgain = 2;
	constexpr uint8 TexelDeforming = 4;

	FNaniteDeformationUVTest Test;

	const FSkeletalMeshConstAttributes MeshAttributes(MeshDescription);
	const TVertexInstanceAttributesConstRef<FVector2f> VertexInstanceUVs = MeshAttributes.GetVertexInstanceUVs();
	if (!VertexInstanceUVs.IsValid() || UVChannel >= VertexInstanceUVs.GetNumChannels())
	{
		Test.bHasDeformingTriangles = true;
		Test.bInRange = false;
		return Test;
	}

	const bool bAllDeforming = DeformingTriangles == ENaniteDeformingTriangles::All;
	TBitArray<> DeformingVertices(bAllDeforming, MeshDescription.Vertices().GetArraySize());
	for (const FName MorphTargetName : bAllDeforming ? TArray<FName>() : MeshAttributes.GetMorphTargetNames())
	{
		const TVertexAttributesConstRef<FVector3f> PositionDeltas = MeshAttributes.GetVertexMorphPositionDelta(MorphTargetName);
		if (PositionDeltas.IsValid())
		{
			for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
			{
				if (!PositionDeltas.Get(VertexID).IsNearlyZero())
				{
					DeformingVertices[VertexID.GetValue()] = true;
				}
			}
		}

		// The atlas holds normal deltas too, and a morph target can have those alone
		const TVertexInstanceAttributesConstRef<FVector3f> NormalDeltas = MeshAttributes.GetVertexInstanceMorphNormalDelta(MorphTargetName);
		if (NormalDeltas.IsValid())
		{
			for (const FVertexInstanceID VertexInstanceID : MeshDescription.VertexInstances().GetElementIDs())
			{
				if (!NormalDeltas.Get(VertexInstanceID).IsNearlyZero())
				{
					DeformingVertices[MeshDescription.GetVertexInstanceVertex(VertexInstanceID).GetValue()] = true;
				}
			}
		}
	}

	// The build recomputes the normal deltas of morph targets that have none: a vertex that moves turns the normals of the vertices it
	// shares a triangle with, so those deform as well.
	if (!bAllDeforming)
	{
		TBitArray<> NeighborVertices(false, DeformingVertices.Num());
		for (const FTriangleID TriangleID : MeshDescription.Triangles().GetElementIDs())
		{
			FVertexID TriangleVertices[3];
			bool bHasDeformingVertex = false;
			for (int32 CornerIndex = 0; CornerIndex < 3; CornerIndex++)
			{
				TriangleVertices[CornerIndex] = MeshDescription.GetVertexInstanceVertex(MeshDescription.GetTriangleVertexInstance(TriangleID, CornerIndex));
				bHasDeformingVertex |= DeformingVertices[TriangleVertices[CornerIndex].GetValue()];
			}

			if (bHasDeformingVertex)
			{
				for (const FVertexID VertexID : TriangleVertices)
				{
					NeighborVertices[VertexID.GetValue()] = true;
				}
			}
		}
		DeformingVertices.CombineWithBitwiseOR(NeighborVertices, EBitwiseOperatorFlags::MaxSize);
	}

	const TVertexAttributesConstRef<FVector3f> VertexPositions = MeshAttributes.GetVertexPositions();

	TArray<uint8> Texels;
	Texels.SetNumZeroed(GridSize * GridSize);

	// Where triangles that don't deform have all their UVs: their vertices sample the atlas there
	TArray<FIntPoint> CollapsedTexels;

	for (const FTriangleID TriangleID : MeshDescription.Triangles().GetElementIDs())
	{
		FVector2d Corners[3];
		FVector3f Positions[3];
		bool bDeforming = false;
		for (int32 CornerIndex = 0; CornerIndex < 3; CornerIndex++)
		{
			const FVertexInstanceID VertexInstanceID = MeshDescription.GetTriangleVertexInstance(TriangleID, CornerIndex);
			const FVector2f UV = VertexInstanceUVs.Get(VertexInstanceID, UVChannel);
			Test.bInRange &= UV.X >= -UE_KINDA_SMALL_NUMBER && UV.X <= 1.0f + UE_KINDA_SMALL_NUMBER
				&& UV.Y >= -UE_KINDA_SMALL_NUMBER && UV.Y <= 1.0f + UE_KINDA_SMALL_NUMBER;
			Corners[CornerIndex] = FVector2d(UV) * double(GridSize);
			const FVertexID VertexID = MeshDescription.GetVertexInstanceVertex(VertexInstanceID);
			Positions[CornerIndex] = VertexPositions.Get(VertexID);
			bDeforming |= DeformingVertices[VertexID.GetValue()];
		}
		Test.bHasDeformingTriangles |= bDeforming;
		Test.NumDeformingTriangles += bDeforming ? 1 : 0;

		const double Area = FVector2d::CrossProduct(Corners[1] - Corners[0], Corners[2] - Corners[0]);
		if (FMath::Abs(Area) < UE_DOUBLE_SMALL_NUMBER)
		{
			const bool bHasAreaOnMesh = !FVector3f::CrossProduct(Positions[1] - Positions[0], Positions[2] - Positions[0]).IsNearlyZero();
			Test.NumUnmappedTriangles += (bDeforming && bHasAreaOnMesh) ? 1 : 0;
			if (!bDeforming && bHasAreaOnMesh)
			{
				CollapsedTexels.Emplace(
					FMath::Clamp(FMath::FloorToInt32(Corners[0].X), 0, GridSize - 1),
					FMath::Clamp(FMath::FloorToInt32(Corners[0].Y), 0, GridSize - 1));
			}
			continue;
		}

		// A texel is covered when its center is strictly inside: the two triangles of an edge never both cover a texel
		const double Winding = Area > 0.0 ? 1.0 : -1.0;
		const FVector2d Min = FVector2d::Min(Corners[0], FVector2d::Min(Corners[1], Corners[2]));
		const FVector2d Max = FVector2d::Max(Corners[0], FVector2d::Max(Corners[1], Corners[2]));
		const int32 MinX = FMath::Clamp(FMath::FloorToInt32(Min.X), 0, GridSize - 1);
		const int32 MinY = FMath::Clamp(FMath::FloorToInt32(Min.Y), 0, GridSize - 1);
		const int32 MaxX = FMath::Clamp(FMath::FloorToInt32(Max.X), 0, GridSize - 1);
		const int32 MaxY = FMath::Clamp(FMath::FloorToInt32(Max.Y), 0, GridSize - 1);
		for (int32 Y = MinY; Y <= MaxY; Y++)
		{
			for (int32 X = MinX; X <= MaxX; X++)
			{
				const FVector2d Center(double(X) + 0.5, double(Y) + 0.5);
				const bool bInside =
					   Winding * FVector2d::CrossProduct(Corners[1] - Corners[0], Center - Corners[0]) > 0.0
					&& Winding * FVector2d::CrossProduct(Corners[2] - Corners[1], Center - Corners[1]) > 0.0
					&& Winding * FVector2d::CrossProduct(Corners[0] - Corners[2], Center - Corners[2]) > 0.0;
				if (bInside)
				{
					uint8& Texel = Texels[X + Y * GridSize];
					Texel |= ((Texel & TexelCovered) ? TexelCoveredAgain : TexelCovered) | (bDeforming ? TexelDeforming : 0);
				}
			}
		}
	}

	// Such a triangle moves with the deforming triangle its UVs are on
	for (const FIntPoint CollapsedTexel : CollapsedTexels)
	{
		Test.NumUnmappedTriangles += (Texels[CollapsedTexel.X + CollapsedTexel.Y * GridSize] & TexelDeforming) ? 1 : 0;
	}

	for (const uint8 Texel : Texels)
	{
		if (Texel & TexelDeforming)
		{
			Test.NumDeformingTexels++;
			Test.NumOverlappedTexels += (Texel & TexelCoveredAgain) ? 1 : 0;
		}
	}

	return Test;
}

/** Context data for a skeletal mesh build */
class FContext
{
public:
	USkeletalMesh*						SkeletalMesh			= nullptr;
	IMeshUtilities*						MeshUtilities			= nullptr;
	Nanite::IBuilderModule*				NaniteBuilder			= nullptr;
	const FSkeletalMeshLODInfo*			LODInfo					= nullptr;
	const FMeshDescription* 			SourceMeshDescription	= nullptr;
	FMeshDescription*					FallbackMeshDescription	= nullptr;
	const ITargetPlatform*				TargetPlatform			= nullptr;
	FSkeletalMeshImportData 			ImportData;
	IMeshUtilities::MeshBuildOptions	Options;
	Nanite::FInputAssemblyData			NaniteAssemblyData;
	FMeshNaniteSettings 				NaniteSettings;
	TUniquePtr<FSkeletalMeshLODModel>	LODModelClone;
	/** The source with the UV channel generated for the Nanite deformation atlas, when the build continues from it (InitNaniteDeformationUVs). */
	TUniquePtr<FMeshDescription>		NaniteDeformationMeshDescription;
	/** The UV channel the Nanite deformation atlas is laid out over; INDEX_NONE on meshes that don't use it. */
	int32								NaniteDeformationUVChannel = INDEX_NONE;
	int32 								LODIndex				= INDEX_NONE;
	bool								bNaniteAssembly 		= false;
	bool								bNaniteAssemblyPart		= false;
	bool								bRegenDepLODs			= false;
	bool								bBuildNaniteResources 	= false;
	bool								bBuildNaniteFallback	= false;
	Nanite::FMeshDataSectionArray		NaniteFallbackMeshSections;
	const FSkeletalMeshUnifiedBoneIndices UnifiedBoneIndices;

	FContext(
		const FSkeletalMeshBuildParameters& InBuildParameters,
		const FMeshDescription* InSourceMeshDescription,
		FMeshDescription* OutFallbackMeshDescription,
		bool bInBuildNaniteResources,
		bool bInBuildNaniteFallback,
		Nanite::FMeshDataSectionArray&& InNaniteFallbackMeshSections = {},
		TConstArrayView<uint16> UnifiedBoneMap = {}
	)
		: SkeletalMesh(InBuildParameters.SkeletalMesh)
		, MeshUtilities(&FModuleManager::Get().LoadModuleChecked<IMeshUtilities>("MeshUtilities"))
		, SourceMeshDescription(InSourceMeshDescription)
		, FallbackMeshDescription(OutFallbackMeshDescription)
		, TargetPlatform(InBuildParameters.TargetPlatform)
		, LODIndex(InBuildParameters.LODIndex)
		, bRegenDepLODs(InBuildParameters.bRegenDepLODs)
		, bBuildNaniteResources(bInBuildNaniteResources)
		, bBuildNaniteFallback(bInBuildNaniteFallback)
		, NaniteFallbackMeshSections(InNaniteFallbackMeshSections)
		, UnifiedBoneIndices(UnifiedBoneMap)
	{
		if ((bInBuildNaniteResources || bInBuildNaniteFallback) && SkeletalMesh->IsNaniteEnabled())
		{
			NaniteBuilder = &Nanite::IBuilderModule::Get();
			bNaniteAssembly = SkeletalMesh->IsNaniteAssembly();

			if (SkeletalMesh->BuildsNaniteDeformationData())
			{
				InitNaniteDeformationUVs();
			}
		}

		Init();
	}

	FContext(const FContext& ParentContext, USkeletalMesh& AssemblyPartMesh)
		: SkeletalMesh(&AssemblyPartMesh)
		, MeshUtilities(ParentContext.MeshUtilities)
		, NaniteBuilder(ParentContext.NaniteBuilder)
		, TargetPlatform(ParentContext.TargetPlatform)
		, LODIndex(0)
		, bNaniteAssemblyPart(true)
		, UnifiedBoneIndices(ParentContext.UnifiedBoneIndices)
	{
		SourceMeshDescription = AssemblyPartMesh.GetMeshDescription(LODIndex);
		Init(&ParentContext);
	}

	bool IsNaniteBuildEnabled() const		{ return NaniteBuilder != nullptr; }
	bool IsNaniteAssemblyBuild() const		{ return bNaniteAssembly; }
	bool IsNaniteAssemblyPartBuild() const	{ return bNaniteAssemblyPart; }
	
	FSkeletalMeshLODModel& GetLODModel()
	{
		if (LODModelClone.IsValid())
		{
			return *LODModelClone;
		}

		// NOTE: We don't cache this because some build steps (like reductions) might cause it to be reallocated
		return SkeletalMesh->GetImportedModel()->LODModels[LODIndex];
	}

	int32 GetNumTexCoords() const
	{
		//We need to send rendering at least one tex coord buffer
		return FMath::Max<int32>(1, ImportData.NumTexCoords);
	}

	void UnbindClothingAndBackup()
	{
		//We want to backup in case the LODModel is regenerated, this data is use to validate in the UI if the ddc must be rebuild
		BackupBuildStringID = SkeletalMesh->GetImportedModel()->LODModels[LODIndex].BuildStringID;
		constexpr bool bBackupUnmappedBindings = true;  // Repair the partially bound sections during the rebuild
		FLODUtilities::UnbindClothingAndBackup(SkeletalMesh, ClothingBindings, LODIndex, bBackupUnmappedBindings);
	}

	void BuildLODModel()
	{
		FSkeletalMeshLODModel& LODModel = GetLODModel();

		if (SkeletalMesh->ShouldUseDirectConversion())
		{
			// When building into a temporary LODModelClone (e.g. Nanite assembly part) or a pre-fallback Nanite pass
			// (where LOD 0 will be rebuilt from the fallback mesh), do not overwrite the asset's real morph targets.
			const TConstArrayView<FName> TargetMorphTargetNames = (LODModelClone.IsValid() || bBuildNaniteFallback)
				? TConstArrayView<FName>()
				: SkeletalMesh->GetMorphTargetNames();
			BuildSkeletalMesh(
				LODModel,
				TargetMorphTargetNames,
				FString::Printf(TEXT("%s (LOD %d)"), *SkeletalMesh->GetPackage()->GetPathName(), LODIndex),
				LODIndex,
				*SourceMeshDescription,
				SkeletalMesh->GetMaterials(),
				SkeletalMesh->GetRefSkeleton(),
				SkeletalMesh->GetSourceModel(LODIndex).VertexAttributes,
				Options
				);
		}
		else
		{
			TArray<FVector3f> LODPoints;
			TArray<SkeletalMeshImportData::FMeshWedge> LODWedges;
			TArray<SkeletalMeshImportData::FMeshFace> LODFaces;
			TArray<SkeletalMeshImportData::FVertInfluence> LODInfluences;
			TArray<int32> LODPointToRawMap;
			ImportData.CopyLODImportData(LODPoints, LODWedges, LODFaces, LODInfluences, LODPointToRawMap);

			// BaseLOD needs to make sure the source data fit with the skeletal mesh materials array before using MeshUtilities.BuildSkeletalMesh
			FLODUtilities::AdjustImportDataFaceMaterialIndex(SkeletalMesh->GetMaterials(), ImportData.Materials, LODFaces, LODIndex);

			// Create skinning streams for NewModel.
			MeshUtilities->BuildSkeletalMesh(
				LODModel, 
				SkeletalMesh->GetPathName(),
				SkeletalMesh->GetRefSkeleton(),
				LODInfluences,
				LODWedges,
				LODFaces,
				LODPoints,
				LODPointToRawMap,
				Options
			);

			// Ensure consistent output for DDC determinism
			if (!ImportData.bHasVertexColors)
			{
				for (FSkelMeshSection& Section : LODModel.Sections)
				{
					for (FSoftSkinVertex& Vertex : Section.SoftVertices)
					{
						Vertex.Color = FColor::White;
					}
				}
			}
			// Set texture coordinate count on the new model.
			LODModel.NumTexCoords = GetNumTexCoords();
		}


		// Cache the vertex/triangle count in the InlineReductionCacheData so we can know if the LODModel need reduction or not.
		TArray<FInlineReductionCacheData>& InlineReductionCacheDatas = SkeletalMesh->GetImportedModel()->InlineReductionCacheDatas;
		if (!InlineReductionCacheDatas.IsValidIndex(LODIndex))
		{
			InlineReductionCacheDatas.AddDefaulted((LODIndex + 1) - InlineReductionCacheDatas.Num());
		}
		if (ensure(InlineReductionCacheDatas.IsValidIndex(LODIndex)))
		{
			InlineReductionCacheDatas[LODIndex].SetCacheGeometryInfo(LODModel);
		}

		AddEmptySectionsForMissingNaniteFallbackMaterials(LODModel, NaniteFallbackMeshSections);
		
		// Re-Apply the user section changes, the UserSectionsData is map to original section and should match the built LODModel
		LODModel.SyncronizeUserSectionsDataArray();
	}

	bool BuildNaniteAssemblyData()
	{
		if (!NaniteAssembliesSupported())
		{
			UE_LOGF(LogSkeletalMesh, Warning,
				"Failed to build Nanite Assembly skeletal mesh %ls. Nanite assemblies are not enabled for the project. "
				"Enable Nanite Foliage in the project settings or configure r.Nanite.AllowAssemblies=1 to enable support.",
				*SkeletalMesh->GetPathName());
			return false;
		}
		if (!SkeletalMesh->HasCachedNaniteAssemblyReferences())
		{
			UE_LOGF(LogSkeletalMesh, Warning,
				"Failed to build Nanite Assembly skeletal mesh %ls. The referenced skeletal meshes were not cached before build.",
				*SkeletalMesh->GetPathName());
			return false;
		}

		// Get the assembly references that should have been resolved before build
		const FNaniteAssemblyData& InAssemblyData = NaniteSettings.NaniteAssemblyData;
		const TArray<TObjectPtr<USkeletalMesh>>& PartReferences = SkeletalMesh->GetCachedNaniteAssemblyReferences();
		check(PartReferences.Num() == InAssemblyData.Parts.Num());

		TMap<USkeletalMesh*, Nanite::FAssemblyPartResourceRef> ResourceLookup;
		ResourceLookup.Reserve(PartReferences.Num());

		for (int32 PartIndex = 0; PartIndex < InAssemblyData.Parts.Num(); ++PartIndex)
		{
			Nanite::FAssemblyPartResourceRef Resource;

			if (USkeletalMesh* PartMesh = PartReferences[PartIndex])
			{
				if (Nanite::FAssemblyPartResourceRef* ExistingResource = ResourceLookup.Find(PartMesh))
				{
					Resource = *ExistingResource;
				}
				else
				{
					FContext ChildContext(*this, *PartMesh);
					
					// HACK: We need this LOD model to be updated from source mesh description in case it's been reduced.
					// TODO: Eliminate the need for this by building Nanite input data from the import data instead
					ChildContext.BuildLODModel();
					
					Resource = ChildContext.BuildNaniteAssemblyPart();
					ResourceLookup.Add(PartMesh, Resource);
				}
			}

			if (!Resource.IsValid())
			{
				UE_LOGF(LogSkeletalMesh, Warning, 
					"Failed to build Nanite Assembly part from skeletal mesh (%ls). See previous line(s) for details.",
					*InAssemblyData.Parts[PartIndex].MeshObjectPath.GetAssetName());
				return false;
			}

			auto& OutPart = NaniteAssemblyData.Parts.AddDefaulted_GetRef();
			OutPart.Resource = Resource;
		
			// Apply the material remap
			const TArray<int32>& MaterialRemap = InAssemblyData.Parts[PartIndex].MaterialRemap;
			for (int32 i = 0; i < Nanite::MaxSectionArraySize; ++i)
			{
				if (MaterialRemap.Num() == 0)
				{
					// No remaps = match indices
					OutPart.MaterialRemap[i] = i;
				}
				else if (MaterialRemap.IsValidIndex(i))
				{
					OutPart.MaterialRemap[i] = MaterialRemap[i];
				}
				else
				{
					// Index is unrepresented in the remap (may not be a valid index). Fallback on a valid material index
					OutPart.MaterialRemap[i] = 0;
				}
			}
		}

		NaniteAssemblyData.Nodes = InAssemblyData.Nodes;

		return true;
	}

	bool BuildNanite(FSkeletalMeshRenderData& OutRenderData)
	{
		check(IsNaniteBuildEnabled());
		check(!IsNaniteAssemblyBuild() || NaniteAssemblyData.IsValid());
	
		Nanite::IBuilderModule::FInputMeshData InputMeshData;
		InitNaniteBuildInput(InputMeshData);

		const bool bGenerateFallback = AllowFallbackGeneration();
		Nanite::IBuilderModule::FOutputMeshData FallbackMeshData;

		Nanite::FResources& NaniteResources = *OutRenderData.NaniteResourcesPtr.Get();

		// Decide if we need to build the resources or if we can skip them, as an optimization.
		bool bBuildSucceeded;
		if (bBuildNaniteResources)
		{
		#if WITH_EDITORONLY_DATA
			// Diagnostic byte breakdown (in-memory only; read by DumpNaniteMeshStats after a rebuild).
			// Only a resource build fills it. Each one starts from a new breakdown, so a failed build leaves no data from an earlier one.
			OutRenderData.NaniteMeshDataStats = MakePimpl<Nanite::FNaniteMeshDataStats>();
		#endif
			bBuildSucceeded = NaniteBuilder->Build(
				NaniteResources,
				InputMeshData,
				bGenerateFallback ? &FallbackMeshData : nullptr,
				nullptr, // OutRayTracingFallbackMeshData
				nullptr, // RayTracingFallbackBuildSettings
				NaniteSettings,
				IsNaniteAssemblyBuild() ? &NaniteAssemblyData : nullptr,
			#if WITH_EDITORONLY_DATA
				OutRenderData.NaniteMeshDataStats.Get());
			#else
				nullptr);
			#endif
		}
		else
		{
			// We only need Nanite builder for generating a reduced fallback
			check(bGenerateFallback);
			bBuildSucceeded = NaniteBuilder->BuildFallbackMesh(
				InputMeshData,
				FallbackMeshData,
				nullptr, // OutRayTracingFallbackMeshData
				nullptr, // RayTracingFallbackBuildSettings
				NaniteSettings,
				IsNaniteAssemblyBuild() ? &NaniteAssemblyData : nullptr);
		}

		// Fill out the mesh description for non-Nanite build/reduction
		if (bBuildSucceeded && bGenerateFallback)
		{
			check(FallbackMeshDescription);
			BuildNaniteFallbackMeshDescription(SkeletalMesh, FallbackMeshData, *FallbackMeshDescription, UnifiedBoneIndices);

			NaniteFallbackMeshSections = MoveTemp(FallbackMeshData.Sections);
		}

		return bBuildSucceeded;
	}

	Nanite::FAssemblyPartResourceRef BuildNaniteAssemblyPart()
	{
		check(IsNaniteAssemblyPartBuild());
		check(NaniteAssembliesSupported());

		Nanite::IBuilderModule::FInputMeshData InputMeshData;
		InitNaniteBuildInput(InputMeshData);

		return NaniteBuilder->BuildAssemblyPart(InputMeshData, NaniteSettings);
	}

	void RestoreClothingFromBackup()
	{
		FLODUtilities::RestoreClothingFromBackup(SkeletalMesh, ClothingBindings, LODIndex);

		FSkeletalMeshLODModel& LODModel = GetLODModel();
		LODModel.SyncronizeUserSectionsDataArray();
		LODModel.NumTexCoords = GetNumTexCoords();
		LODModel.BuildStringID = BackupBuildStringID;
	}

	void BuildMorphTargets()
	{
		if (ImportData.MorphTargetNames.Num() > 0)
		{
			FLODUtilities::BuildMorphTargets(SkeletalMesh, *SourceMeshDescription, ImportData, LODIndex, !Options.bComputeNormals, !Options.bComputeTangents, Options.bUseMikkTSpace, Options.OverlappingThresholds);
		}
	}

	void UpdateAlternateSkinWeights()
	{
		// Clear out any existing alternate skin weights from the working LOD model. We will be fully rebuilding them below.
		GetLODModel().SkinWeightProfiles.Reset();
		
		for (const FSkinWeightProfileInfo& ProfileInfo : SkeletalMesh->GetSkinWeightProfiles())
		{			
			FLODUtilities::UpdateAlternateSkinWeights(SkeletalMesh, ProfileInfo.Name, LODIndex, Options);
		}
	}

	void UpdateLODInfoVertexAttributes()
	{
		FLODUtilities::UpdateLODInfoVertexAttributes(SkeletalMesh, LODIndex, LODIndex, /*CopyAttributeValues*/true);
	}

	void PerformReductions()
	{
		FSkeletalMeshUpdateContext UpdateContext;
		UpdateContext.SkeletalMesh = SkeletalMesh;

		// We are reduce ourself in this case we reduce ourself from the original data and return true.
		if (SkeletalMesh->IsReductionActive(LODIndex))
		{
			// Update the original reduction data since we just build a new LODModel.
			if (LODInfo->ReductionSettings.BaseLOD == LODIndex && SkeletalMesh->HasMeshDescription(LODIndex))
			{
#if WITH_EDITORONLY_DATA
				if (LODIndex == 0)
				{
					if (const UAssetImportData* AssetImportData = SkeletalMesh->GetAssetImportData())
					{
						SkeletalMesh->GetLODInfo(LODIndex)->SourceImportFilename = AssetImportData->GetFirstFilename();
					}
				}
#endif
			}
			FLODUtilities::SimplifySkeletalMeshLOD(UpdateContext, LODIndex, TargetPlatform, false);
		}
		else
		{
			if (LODInfo->BonesToRemove.Num() > 0 && SkeletalMesh->GetSkeleton())
			{
				TArray<FName> BonesToRemove;
				BonesToRemove.Reserve(LODInfo->BonesToRemove.Num());
				for (const FBoneReference& BoneReference : LODInfo->BonesToRemove)
				{
					BonesToRemove.Add(BoneReference.BoneName);
				}
				MeshUtilities->RemoveBonesFromMesh(SkeletalMesh, LODIndex, &BonesToRemove);
			}
		}
	}

	void RegenerateDependentLODs()
	{
		if (bRegenDepLODs)
		{
			FLODUtilities::RegenerateDependentLODs(SkeletalMesh, LODIndex, TargetPlatform);
		}
	}

	inline bool AllowFallbackGeneration() const
	{
		return IsNaniteBuildEnabled() && bBuildNaniteFallback && FallbackMeshDescription != nullptr;
	}

private:
	/**
	 * Picks the UV channel the Nanite deformation atlas is laid out over, which deformers reach Nanite vertices through. Channel 0 is
	 * used when its triangles don't overlap where the mesh deforms. Otherwise the build continues from a copy of the source with a channel
	 * added that repacks the charts of channel 0, as the lightmap UVs of a static mesh are generated: the LOD model, the Nanite data and
	 * the fallback mesh all carry it.
	 */
	void InitNaniteDeformationUVs()
	{
		// Charts are packed on a grid of this size, with at least a cell between them: a few texels of an atlas tile, which the atlas is
		// sampled and its curvature measured across
		constexpr int32 PackingResolution = 128;

		NaniteDeformationUVChannel = 0;

		static const IConsoleVariable* CVarUniqueUVs = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Nanite.Skinning.MorphTargets.UniqueUVs"));
		const int32 UniqueUVs = CVarUniqueUVs ? CVarUniqueUVs->GetInt() : 1;
		if (UniqueUVs <= 0)
		{
			return;
		}

		const ENaniteDeformingTriangles DeformingTriangles = SkeletalMesh->GetSupportNaniteDeformation()
			? ENaniteDeformingTriangles::All
			: ENaniteDeformingTriangles::Morphed;

		const FNaniteDeformationUVTest SourceTest = TestNaniteDeformationUVs(*SourceMeshDescription, NaniteDeformationUVChannel, DeformingTriangles);
		if (SourceTest.IsUnique() && UniqueUVs == 1)
		{
			return;
		}

		const FSkeletalMeshConstAttributes SourceAttributes(*SourceMeshDescription);
		const int32 NumUVChannels = SourceAttributes.GetVertexInstanceUVs().IsValid() ? SourceAttributes.GetVertexInstanceUVs().GetNumChannels() : 0;
		if (NumUVChannels == 0 || NumUVChannels >= FMath::Min<int32>(MAX_TEXCOORDS, NANITE_MAX_UVS))
		{
			UE_LOGF(LogSkeletalMesh, Warning,
				"Skeletal mesh %ls: the triangles of UV channel 0 overlap where the mesh deforms (%d of %d texels%ls) and the mesh has no "
				"free UV channel to generate unique UVs in. Deformation will be wrong on the Nanite mesh where triangles share UVs.",
				*SkeletalMesh->GetPathName(), SourceTest.NumOverlappedTexels, SourceTest.NumDeformingTexels,
				SourceTest.bInRange ? TEXT("") : TEXT(", UVs outside 0-1"));
			return;
		}

		TUniquePtr<FMeshDescription> MeshDescription = MakeUnique<FMeshDescription>(*SourceMeshDescription);
		FSkeletalMeshAttributes(*MeshDescription).GetVertexInstanceUVs().SetNumChannels(NumUVChannels + 1);

		FOverlappingCorners OverlappingCorners;
		FStaticMeshOperations::FindOverlappingCorners(OverlappingCorners, *MeshDescription, THRESH_POINTS_ARE_SAME);

		if (!FStaticMeshOperations::CreateLightMapUVLayout(*MeshDescription, 0, NumUVChannels, PackingResolution, ELightmapUVVersion::Latest, OverlappingCorners))
		{
			UE_LOGF(LogSkeletalMesh, Warning,
				"Skeletal mesh %ls: failed to generate unique UVs for the Nanite deformation atlas from UV channel 0. Deformation will be "
				"wrong on the Nanite mesh where triangles share UVs.",
				*SkeletalMesh->GetPathName());
			return;
		}

		// Charts keep their shape: one that folds over itself still does
		const FNaniteDeformationUVTest GeneratedTest = TestNaniteDeformationUVs(*MeshDescription, NumUVChannels, DeformingTriangles);
		UE_CLOGF(!GeneratedTest.IsUnique(), LogSkeletalMesh, Warning,
			"Skeletal mesh %ls: the UVs generated for the Nanite deformation atlas still overlap where the mesh deforms (%d of %d texels). "
			"UV channel 0 has charts that overlap themselves.",
			*SkeletalMesh->GetPathName(), GeneratedTest.NumOverlappedTexels, GeneratedTest.NumDeformingTexels);

		UE_LOGF(LogSkeletalMesh, Log,
			"Skeletal mesh %ls: generated UV channel %d for the Nanite deformation atlas (UV channel 0: %d of %d deforming texels overlapped%ls)",
			*SkeletalMesh->GetPathName(), NumUVChannels, SourceTest.NumOverlappedTexels, SourceTest.NumDeformingTexels,
			SourceTest.bInRange ? TEXT("") : TEXT(", UVs outside 0-1"));

		NaniteDeformationUVChannel = NumUVChannels;
		NaniteDeformationMeshDescription = MoveTemp(MeshDescription);
		SourceMeshDescription = NaniteDeformationMeshDescription.Get();
	}

	void Init(const FContext* ParentContext = nullptr)
	{
		check(SkeletalMesh->GetImportedModel());
		check(SkeletalMesh->GetImportedModel()->LODModels.IsValidIndex(LODIndex));

		LODInfo = SkeletalMesh->GetLODInfo(LODIndex);
		check(LODInfo);

		check(SourceMeshDescription);

		if (IsNaniteAssemblyPartBuild())
		{
			// HACK: For assembly part builds, we work on a copy
			// TODO: Remove this when we no longer have a dependency on it for Nanite build input
			LODModelClone = MakeUnique<FSkeletalMeshLODModel>();
			FSkeletalMeshLODModel::CopyStructure(LODModelClone.Get(), &SkeletalMesh->GetImportedModel()->LODModels[LODIndex]);
		}
		ImportData = FSkeletalMeshImportData::CreateFromMeshDescription(*SourceMeshDescription);
		
		// Build the skeletal mesh using mesh utilities module
		Options.FillOptions(LODInfo->BuildSettings);
		Options.TargetPlatform = TargetPlatform;
		
		// Force the normals or tangent in case the data is missing
		Options.bComputeNormals |= !ImportData.bHasNormals;
		Options.bComputeTangents |= !ImportData.bHasTangents;
		
		// Retain polygon wireframe outlines, if any, when building the mesh
		Options.bKeepPolygons = ImportData.bHasPolygons && SkeletalMesh->GetBuildVersion() >= ESkeletalMeshBuildVersion::PolygonWireframe;

		if (IsNaniteBuildEnabled() || !NaniteFallbackMeshSections.IsEmpty())
		{
			NaniteSettings = SkeletalMesh->NaniteSettings;
			Nanite::CorrectFallbackSettings(NaniteSettings, SourceMeshDescription->Triangles().Num(), IsNaniteAssemblyBuild(), /* bIsRayTracing */ false);
			if (IsNaniteAssemblyPartBuild())
			{
				check(ParentContext != nullptr);
				Nanite::InheritAssemblySettings(NaniteSettings, ParentContext->NaniteSettings);
			}

			// Disable voxelization and warn about it if voxels are not supported
			if (NaniteSettings.ShapePreservation == ENaniteShapePreservation::Voxelize && !NaniteVoxelsSupported())
			{
				UE_LOGF(LogSkeletalMesh, Warning,
					"Skeletal mesh %ls has Shape Preservation set to \"Voxelize\", but voxels aren't enabled for the project. "
					"Voxelization will be disabled for the mesh. Enable Nanite Foliage in the project settings or configure "
					"r.Nanite.AllowVoxels=1 to enable support.",
					*SkeletalMesh->GetFullName());
				NaniteSettings.ShapePreservation = ENaniteShapePreservation::None;
			}

			if (Options.bComputeNormals && ImportData.bHasNormals)
			{
				// Import data has normals, so we always disallow recomputation
				// TODO: Desired behavior?
				Options.bComputeNormals = false;
			}

			// Never recompute tangents
			Options.bComputeTangents = false;

			// Do not cache optimize the index buffer
			Options.bCacheOptimize = false;
		}

		const int32 NumVertexInstances = SourceMeshDescription->VertexInstances().GetArraySize();
		if (NumVertexInstances >= 100000 * 3)
		{
			// Just like static mesh, we disable cache optimization on very high poly 
			// meshes because they are likely not for game rendering, or they are intended
			// for rendering with Nanite.
			Options.bCacheOptimize = false;
		}

		if (IsNaniteAssemblyBuild())
		{
			// Compute the composed ref pose matrices if they are in need of updating
			SkeletalMesh->CalculateInvRefMatrices();

			// The assembly data needs the skeleton's composed ref pose
			const uint32 NumBones = SkeletalMesh->GetRefSkeleton().GetRawBoneNum();
			NaniteAssemblyData.ComposedRefPose.SetNumUninitialized(NumBones);
			for (uint32 i = 0; i < NumBones; ++i)
			{
				NaniteAssemblyData.ComposedRefPose[i] = FMatrix44f(SkeletalMesh->GetComposedRefPoseMatrix(i));
			}

			// When the skeletal mesh uses unified bone indices, give the Nanite builder a remap
			// table so it can convert assembly bone influences from skeleton space to unified
			// space. Without this, vertex bone indices produced from assembly data end up in a
			// different index space than vertex bone indices encoded by InitNaniteBuildInput,
			// and the fallback decode path mis-interprets them.
			if (UnifiedBoneIndices.IsValid())
			{
				NaniteAssemblyData.SkeletonToUnifiedBoneIndex.SetNumUninitialized(NumBones);
				for (uint32 i = 0; i < NumBones; ++i)
				{
					NaniteAssemblyData.SkeletonToUnifiedBoneIndex[i] = UnifiedBoneIndices.GetSkeletonToUnifiedIndex(i);
				}
			}
		}
	}

	void InitNaniteBuildInput(Nanite::IBuilderModule::FInputMeshData& InputMeshData)
	{
		check(IsNaniteBuildEnabled());

		const FSkeletalMeshLODModel& LODModel = GetLODModel();

		// Capture the asset path so the Nanite builder can identify this mesh in any build warnings it emits.
		InputMeshData.DebugName = SkeletalMesh->GetPathName();

		// Build new vertex buffers
		InputMeshData.NumTexCoords = LODModel.NumTexCoords;

		InputMeshData.MaterialIndices.SetNumUninitialized(LODModel.IndexBuffer.Num() / 3);

		InputMeshData.Vertices.Position.SetNumUninitialized(LODModel.NumVertices);
		InputMeshData.Vertices.TangentX.SetNumUninitialized(LODModel.NumVertices);
		InputMeshData.Vertices.TangentY.SetNumUninitialized(LODModel.NumVertices);
		InputMeshData.Vertices.TangentZ.SetNumUninitialized(LODModel.NumVertices);

		InputMeshData.Vertices.UVs.SetNum(LODModel.NumTexCoords);
		for (uint32 UVCoord = 0; UVCoord < LODModel.NumTexCoords; ++UVCoord)
		{
			InputMeshData.Vertices.UVs[UVCoord].SetNumUninitialized(LODModel.NumVertices);
		}
		
		InputMeshData.Vertices.Color.SetNumUninitialized(LODModel.NumVertices);

		// We can save memory by figuring out the max number of influences across all sections instead of allocating MAX_TOTAL_INFLUENCES
		// Also check if any of the sections actually require 16bit, or if 8bit will suffice
		bool b16BitSkinning = false;
		InputMeshData.NumBoneInfluences = 0;
		for (const FSkelMeshSection& Section : LODModel.Sections)
		{
			InputMeshData.NumBoneInfluences = FMath::Max< uint8 >(InputMeshData.NumBoneInfluences, uint32(Section.MaxBoneInfluences));
			b16BitSkinning |= Section.Use16BitBoneIndex();
		}

		InputMeshData.Vertices.BoneIndices.SetNum(InputMeshData.NumBoneInfluences);
		InputMeshData.Vertices.BoneWeights.SetNum(InputMeshData.NumBoneInfluences);
		for (uint32 Influence = 0; Influence < InputMeshData.NumBoneInfluences; ++Influence)
		{
			InputMeshData.Vertices.BoneIndices[Influence].SetNumZeroed(LODModel.NumVertices);
			InputMeshData.Vertices.BoneWeights[Influence].SetNumZeroed(LODModel.NumVertices);
		}

		InputMeshData.TriangleIndices = LODModel.IndexBuffer;

		uint32 CheckIndices = 0;
		uint32 CheckVertices = 0;

		bool bLogOnce = false;

		for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
		{
			const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];

			check(CheckIndices  == Section.BaseIndex);
			check(CheckVertices == Section.BaseVertexIndex);

			for (int32 VertIndex = 0; VertIndex < Section.SoftVertices.Num(); ++VertIndex)
			{
				const FSoftSkinVertex& SoftVertex = Section.SoftVertices[VertIndex];

				InputMeshData.Vertices.Position[Section.BaseVertexIndex + VertIndex] = SoftVertex.Position;
				InputMeshData.Vertices.TangentX[Section.BaseVertexIndex + VertIndex] = SoftVertex.TangentX;
				InputMeshData.Vertices.TangentY[Section.BaseVertexIndex + VertIndex] = SoftVertex.TangentY;
				InputMeshData.Vertices.TangentZ[Section.BaseVertexIndex + VertIndex] = SoftVertex.TangentZ;

				InputMeshData.VertexBounds += SoftVertex.Position;

				for (uint32 UVCoord = 0; UVCoord < LODModel.NumTexCoords; ++UVCoord)
				{
					InputMeshData.Vertices.UVs[UVCoord][Section.BaseVertexIndex + VertIndex] = SoftVertex.UVs[UVCoord];
				}

				for (int32 Influence = 0; Influence < Section.MaxBoneInfluences; ++Influence)
				{
					FBoneIndexType BoneIndex = Section.BoneMap[SoftVertex.InfluenceBones[Influence]];

					if (UnifiedBoneIndices.IsValid())
					{
						const FBoneIndexType PreRemapBoneIndex = BoneIndex;
						const FBoneIndexType PreRemapLocalIndex = SoftVertex.InfluenceBones[Influence];
						const uint16 InfluenceWeight = SoftVertex.InfluenceWeights[Influence];

						// Remap the skeleton index into unified bone index space.
						BoneIndex = UnifiedBoneIndices.GetSkeletonToUnifiedIndex(PreRemapBoneIndex);

						if (BoneIndex == INVALID_BONE_INDEX && InfluenceWeight != 0)
						{
							if (!bLogOnce)
							{
								UE_LOGF(LogSkeletalMesh, Error,
									"Nanite ISKM encode: skeleton bone %u (from Section.BoneMap[%u]) has no unified mapping "
									"but vertex has non-zero weight %u. Nanite vertex would reference an invalid transform slot. "
									"Falling back to bone 0 (root) with zero weight for this influence.",
									(uint32)PreRemapBoneIndex,
									(uint32)PreRemapLocalIndex,
									(uint32)InfluenceWeight);
								bLogOnce = true;
							}
							InputMeshData.Vertices.BoneIndices[Influence][Section.BaseVertexIndex + VertIndex] = 0;
							InputMeshData.Vertices.BoneWeights[Influence][Section.BaseVertexIndex + VertIndex] = 0;
							continue;
						}
					}

					InputMeshData.Vertices.BoneIndices[Influence][Section.BaseVertexIndex + VertIndex] = BoneIndex;
					InputMeshData.Vertices.BoneWeights[Influence][Section.BaseVertexIndex + VertIndex] = SoftVertex.InfluenceWeights[Influence];
				}

				InputMeshData.Vertices.Color[Section.BaseVertexIndex + VertIndex] = SoftVertex.Color;
			}

			for (uint32 MaterialIndex = 0; MaterialIndex < Section.NumTriangles; ++MaterialIndex)
			{
				InputMeshData.MaterialIndices[(CheckIndices / 3) + MaterialIndex] = Section.MaterialIndex;
			}

			CheckIndices += Section.NumTriangles * 3;
			CheckVertices += Section.NumVertices;
		}

		check(CheckVertices == LODModel.NumVertices);
		check(CheckIndices == LODModel.IndexBuffer.Num());

		InputMeshData.TriangleCounts.Add(LODModel.IndexBuffer.Num() / 3);

		InputMeshData.Sections = Nanite::BuildMeshSections(LODModel.Sections);

		InitNaniteClothInput(InputMeshData);

		InputMeshData.DeformationUVChannel = NaniteDeformationUVChannel;
	}

	// Tags the vertices of cloth bound sections with their cloth domain (the clothing asset index on the mesh) and passes the
	// sim meshes, so the Nanite build maps them onto the sim mesh. Clothing is unbound before the Nanite build, so the bindings
	// come from the backup taken by UnbindClothingAndBackup.
	void InitNaniteClothInput(Nanite::IBuilderModule::FInputMeshData& InputMeshData)
	{
		const FSkeletalMeshLODModel& LODModel = GetLODModel();
		const TArray<TObjectPtr<UClothingAssetBase>>& MeshClothingAssets = SkeletalMesh->GetMeshClothingAssets();

		// Cloth domains (clothing asset indices) are build-time int8 vertex attributes
		constexpr int32 MaxClothDomains = MAX_int8;

		// Per triangle, the cloth domain of its section or INDEX_NONE
		TArray<int8> TriangleClothDomains;
		bool bAnyCloth = false;
		for (const ClothingAssetUtils::FClothingAssetMeshBinding& Binding : ClothingBindings)
		{
			if (Binding.LODIndex != LODIndex || !Binding.Asset)
			{
				continue;
			}

			const int32 Domain = MeshClothingAssets.IndexOfByKey(Binding.Asset);
			const UClothingAssetCommon* ClothingAsset = Cast<UClothingAssetCommon>(Binding.Asset);
			if (Domain == INDEX_NONE || Domain >= MaxClothDomains || !ClothingAsset || ClothingAsset->LodData.IsEmpty())
			{
				UE_LOGF(LogSkeletalMesh, Warning, "Nanite cloth: '%ls' clothing asset '%ls' can't be used by Nanite (index %d, max %d); it renders skinned.",
					*SkeletalMesh->GetPathName(), *GetNameSafe(Binding.Asset), Domain, MaxClothDomains);
				continue;
			}

			// Nanite always maps onto the finest sim LOD; coarser sim LODs are upsampled to it at runtime
			if (InputMeshData.ClothDomains.Num() <= Domain)
			{
				InputMeshData.ClothDomains.SetNum(Domain + 1);
			}
			Nanite::FClothDomainInput& DomainInput = InputMeshData.ClothDomains[Domain];
			if (DomainInput.Positions.IsEmpty())
			{
				const FClothPhysicalMeshData& PhysicalMesh = ClothingAsset->LodData[0].PhysicalMeshData;
				DomainInput.Positions	= PhysicalMesh.Vertices;
				DomainInput.Indices		= PhysicalMesh.Indices;
			}

			for (const FSkelMeshSection& Section : LODModel.Sections)
			{
				if (Section.OriginalDataSectionIndex != Binding.SectionIndex)
				{
					continue;
				}

				if (!bAnyCloth)
				{
					TriangleClothDomains.Init(INDEX_NONE, InputMeshData.TriangleIndices.Num() / 3);
					bAnyCloth = true;
				}

				const uint32 FirstTriangle = Section.BaseIndex / 3;
				for (uint32 TriIndex = 0; TriIndex < Section.NumTriangles; ++TriIndex)
				{
					TriangleClothDomains[FirstTriangle + TriIndex] = int8(Domain);
				}
			}
		}

		if (!bAnyCloth)
		{
			InputMeshData.ClothDomains.Empty();
			return;
		}

		// A vertex is cloth when every triangle touching its position belongs to the same clothing asset. Vertices shared with the
		// rest of the mesh (or another clothing asset), such as where cloth is stitched to the body, stay skinned so the seams don't crack.
		const TArray<uint32>& Indices = InputMeshData.TriangleIndices;
		const TArray<FVector3f>& Positions = InputMeshData.Vertices.Position;

		// Keyed by the position's bits with -0 as +0, which compare equal but hash differently
		const auto GetPositionKey = [](const FVector3f& Position)
		{
			return FUintVector3(
				Position.X == 0.0f ? 0u : FMath::AsUInt(Position.X),
				Position.Y == 0.0f ? 0u : FMath::AsUInt(Position.Y),
				Position.Z == 0.0f ? 0u : FMath::AsUInt(Position.Z));
		};

		TMap<FUintVector3, int32> PositionDomains;
		PositionDomains.Reserve(Positions.Num());
		for (int32 Index = 0; Index < Indices.Num(); ++Index)
		{
			const int32 Domain = TriangleClothDomains[Index / 3];
			const FUintVector3 Position = GetPositionKey(Positions[Indices[Index]]);
			if (int32* Existing = PositionDomains.Find(Position))
			{
				*Existing = *Existing == Domain ? Domain : INDEX_NONE;
			}
			else
			{
				PositionDomains.Add(Position, Domain);
			}
		}

		TArray<int8>& VertClothDomains = InputMeshData.Vertices.ClothDomain;
		VertClothDomains.Init(INDEX_NONE, Positions.Num());
		for (const uint32 VertIndex : Indices)
		{
			VertClothDomains[VertIndex] = int8(PositionDomains.FindChecked(GetPositionKey(Positions[VertIndex])));
		}
	}

	FString BackupBuildStringID;
	TArray<ClothingAssetUtils::FClothingAssetMeshBinding> ClothingBindings;
};

} // namespace SkeletalMeshBuilderPrivate


FSkeletalMeshBuilder::FSkeletalMeshBuilder()
{
}

static bool FinalizeContext(FScopedSlowTask& SlowTask, SkeletalMeshBuilderPrivate::FContext& Context)
{
	if (!Context.SkeletalMesh->ShouldUseDirectConversion())
	{
		// Re-apply the morph target
		SlowTask.EnterProgressFrame(1.0f, LOCTEXT("RebuildMorphTarget", "Rebuilding morph targets..."));
		Context.BuildMorphTargets();

		// Re-apply the alternate skinning it must be after the inline reduction
		SlowTask.EnterProgressFrame(1.0f, LOCTEXT("RebuildAlternateSkinning", "Rebuilding alternate skinning..."));
		Context.UpdateAlternateSkinWeights();

		// Copy vertex attribute definitions and their values from the import model.
		Context.UpdateLODInfoVertexAttributes();
	}

	SlowTask.EnterProgressFrame(1.0f, LOCTEXT("RegenerateLOD", "Regenerate LOD..."));
	Context.PerformReductions();

	// Re-apply the clothing using the UserSectionsData, this will ensure we remap correctly the cloth if the reduction has change the number of sections
	SlowTask.EnterProgressFrame(1.0f, LOCTEXT("RebuildClothing", "Rebuilding clothing..."));
	Context.RestoreClothingFromBackup();

	if (!Context.SkeletalMesh->ShouldUseDirectConversion())
	{
		SlowTask.EnterProgressFrame(1.0f, LOCTEXT("RegenerateDependentLODs", "Regenerate Dependent LODs..."));
		Context.RegenerateDependentLODs();
	}

	return true;
}

static bool BuildNanite(FScopedSlowTask& SlowTask, SkeletalMeshBuilderPrivate::FContext& Context, FSkeletalMeshRenderData& OutRenderData)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkeletalMeshBuilder::BuildNanite);

	check(Context.IsNaniteBuildEnabled());

	ClearNaniteResources(OutRenderData.NaniteResourcesPtr);

	if (Context.IsNaniteAssemblyBuild())
	{
		SlowTask.EnterProgressFrame(1.0f, LOCTEXT( "BuildingNaniteAssembly", "Building Nanite assembly parts..."));
		if (!Context.BuildNaniteAssemblyData())
		{
			return false;
		}
	}

	SlowTask.EnterProgressFrame(1.0f, LOCTEXT("BuildingNaniteData", "Building Nanite data..."));

	bool bBuildSuccess = Context.BuildNanite(OutRenderData);
	if (!bBuildSuccess)
	{
		UE_LOGF(LogSkeletalMesh, Error, "Failed to build Nanite for skeletal mesh. See previous line(s) for details.");
	}

	return bBuildSuccess;
}

bool FSkeletalMeshBuilder::Build(FSkeletalMeshRenderData& OutRenderData, const FSkeletalMeshBuildParameters& SkeletalMeshBuildParameters)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkeletalMeshBuilder::Build);

	FMeshDescription* MeshDescriptionPtr = SkeletalMeshBuildParameters.SkeletalMesh->GetMeshDescription(SkeletalMeshBuildParameters.LODIndex);
	if (!MeshDescriptionPtr)
	{
		UE_LOGF(LogSkeletalMesh, Error, "Failed to build skeletal mesh. Invalid Mesh Description at LODIndex %d", SkeletalMeshBuildParameters.LODIndex);
		return false;
	}

	const bool bIsAssembly = SkeletalMeshBuildParameters.SkeletalMesh->IsNaniteAssembly();
	const bool bTargetSupportsNanite = DoesTargetPlatformSupportNanite(SkeletalMeshBuildParameters.TargetPlatform);
	const bool bFallbackPotentiallyReduced = Nanite::IsFallbackPotentiallyReduced(SkeletalMeshBuildParameters.SkeletalMesh);
	const bool bBuildNanite = SkeletalMeshBuildParameters.SkeletalMesh->IsNaniteEnabled() && SkeletalMeshBuildParameters.LODIndex == 0;
	
	// Optimization: We know that Nanite platforms do not share DDC cache with non-Nanite platforms for skeletal meshes
	// that have unreduced fallbacks (see USkeletalMesh::BuildDerivedDataKey), so building Nanite for this mesh is
	// unnecessary. It's not used to generate the non-Nanite mesh and the Nanite resources would be stripped at cook
	// time and remain unused by any consumer of the built cache.
	const bool bBuildNaniteResources = bBuildNanite && (bTargetSupportsNanite || bFallbackPotentiallyReduced);
	const bool bBuildNaniteFallback = bBuildNanite && bFallbackPotentiallyReduced;

	const float TaskTotal = 
		5.01f /*FinalizeContext*/ + 
		1.0f /* BuildLODModel */ +
		(bBuildNanite ? 1.0f : 0.0f) +
		(bBuildNanite && bIsAssembly ? 1.0f : 0.0f);

	FScopedSlowTask SlowTask(TaskTotal, NSLOCTEXT("SkeletalMeshBuilder", "BuildingSkeletalMeshLOD", "Building skeletal mesh LOD"));
	SlowTask.MakeDialog();

	// Prevent any PostEdit change during the build
	FScopedSkeletalMeshPostEditChange ScopedPostEditChange(SkeletalMeshBuildParameters.SkeletalMesh, false, false);

	if (bBuildNaniteFallback)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FSkeletalMeshBuilder::BuildNanite);

		FMeshDescription FallbackMeshDescription;
		Nanite::FMeshDataSectionArray NaniteFallbackMeshSections;
		{
			SkeletalMeshBuilderPrivate::FContext NaniteContext(
				SkeletalMeshBuildParameters,
				MeshDescriptionPtr,
				&FallbackMeshDescription,
				bBuildNaniteResources,
				bBuildNaniteFallback,
				{},
				OutRenderData.GetUnifiedBoneMap()
			);
			check(NaniteContext.IsNaniteBuildEnabled());

			// Unbind any existing clothing assets before we reimport the geometry
			NaniteContext.UnbindClothingAndBackup();

			NaniteContext.BuildLODModel();

			if (!BuildNanite(SlowTask, NaniteContext, OutRenderData))
			{
				return false;
			}

			NaniteFallbackMeshSections = MoveTemp(NaniteContext.NaniteFallbackMeshSections);
		}

		SkeletalMeshBuilderPrivate::FContext Context(
			SkeletalMeshBuildParameters,
			&FallbackMeshDescription,
			nullptr /* FallbackMeshDescription */,
			false /* bBuildNanite */,
			false /* bBuildNaniteFallback */,
			MoveTemp(NaniteFallbackMeshSections),
			OutRenderData.GetUnifiedBoneMap()
		);

		SlowTask.EnterProgressFrame(1.0f);
		Context.BuildLODModel();

		return FinalizeContext(SlowTask, Context);
	}
	else
	{
		SkeletalMeshBuilderPrivate::FContext Context(
			SkeletalMeshBuildParameters,
			MeshDescriptionPtr,
			nullptr /* FallbackMeshDescription */,
			bBuildNaniteResources,
			false /* bBuildNaniteFallback */,
			{},
			OutRenderData.GetUnifiedBoneMap()
		);

		// Unbind any existing clothing assets before we reimport the geometry
		Context.UnbindClothingAndBackup();

		SlowTask.EnterProgressFrame(1.0f);
		Context.BuildLODModel();

		if (bBuildNaniteResources)
		{
			if (!BuildNanite(SlowTask, Context, OutRenderData))
			{
				return false;
			}
		}

		return FinalizeContext(SlowTask, Context);
	}
}

namespace UE::SkeletalMeshBuilder
{

// How the LOD model of a LOD comes about when all the LODs of a mesh are built together.
enum class ELODBuildKind : uint8
{
	// The LOD has nothing to be built from. Its LOD model is left as it is.
	Keep,
	// Built from the mesh description of the LOD itself, which is first reduced in place if its reduction settings ask for it.
	Source,
	// Built by reducing the mesh that another LOD was built from.
	Generated,
};

// What is kept of a section of a LOD while the LOD is built again, to find its user section data and LODMaterialMap entry afterwards.
struct FPreviousSection
{
	int32 MaterialIndex = INDEX_NONE;
	int32 OriginalDataSectionIndex = INDEX_NONE;
	int32 MaterialMapOverride = INDEX_NONE;

	// Set for a section that was split off another one to stay under the bone limit. It shares the user section data of that section.
	bool bIsChunk = false;
};

// What the tasks that build a LOD work with. The skeletal mesh can't be queried from the tasks while it's being built, so
// everything they need from it is gathered here before they start.
struct FLODBuildState
{
	ELODBuildKind Kind = ELODBuildKind::Keep;

	// The LOD whose mesh this LOD is reduced from. The LOD itself if it can only be reduced in place.
	int32 BaseLODIndex = INDEX_NONE;

	bool bReduce = false;
	bool bRemapMorphTargets = false;

	// Set when the LOD model was already built from SourceMesh while building Nanite, and nothing further changes the mesh.
	bool bLODModelIsBuilt = false;

	// Set when SourceMesh was replaced by a reduced Nanite fallback mesh (whose vertex/instance IDs are newly
	// generated rather than the original source-model IDs).
	bool bIsNaniteFallback = false;

	// The mesh description of a Source LOD. Stands in for the vertex and triangle counts of the LOD when deciding whether to reduce it in place.
	const FMeshDescription* SourceMesh = nullptr;
	uint32 SourceVertexCount = 0;
	uint32 SourceTriangleCount = 0;

	// Set for a Source LOD that a later LOD is generated from.
	bool bIsBaseOfGeneratedLOD = false;

	// SourceMesh with the normals and tangents that BuildOptions asked for, for a Source LOD whose mesh is given to the reducer.
	// BuildOptions no longer asks for them once this is set.
	TOptional<FMutableMeshDescription> MeshWithBuiltNormals;
	bool bMorphNormalsNeedRebuilding = false;

	// The sections of the unreduced mesh that the LOD goes back to. Sections are identified by their index in this list.
	TArray<FSectionPolygonGroups> SourceSections;

	// The mesh the LOD model is built from, once the mesh task of the LOD has run. Null if there is nothing to build it from.
	// It is either ChangedMesh, or the mesh of another LOD or the skeletal mesh when that could be used as it is.
	const FMeshDescription* ResultMesh = nullptr;
	FMeshDescription ChangedMesh;
	bool bMeshWasReduced = false;

	FString MeshPath;
	IMeshUtilities::MeshBuildOptions BuildOptions;
	const TArray<FSkeletalMeshVertexAttributeInfo>* VertexAttributeInfos = nullptr;

	FSkeletalMeshOptimizationSettings ReductionSettings;
	TArray<FName> BonesToRemove;
	TArray<FName> BonesToPrioritize;
	TArray<int32> SectionsToPrioritize;
	TArray<int32> SectionsToExclude;
	float WeightOfPrioritization = 1.0f;

	// The bake pose of the LOD as one matrix per bone of the ref skeleton, relative to the reference pose. Empty if there is none.
	TArray<FMatrix> BakePoseTransforms;

	TArray<ClothingAssetUtils::FClothingAssetMeshBinding> ClothingBindings;

	// The sections that the LOD model of a Generated LOD had before the build.
	TArray<FPreviousSection> PreviousSections;

	UE::Tasks::FTask MeshTask;
	bool bLODModelBuildSucceeded = false;
};

static const IMeshReduction* GetSkeletalMeshReduction()
{
	const IMeshReductionManagerModule& ReductionModule = FModuleManager::Get().LoadModuleChecked<IMeshReductionManagerModule>("MeshReductionInterface");
	const IMeshReduction* MeshReduction = ReductionModule.GetSkeletalMeshReductionInterface();
	return (MeshReduction && MeshReduction->IsSupported()) ? MeshReduction : nullptr;
}

// Returns the matrix of every bone of the ref skeleton that puts a mesh in the bake pose of a LOD, relative to the reference pose.
// They are matrices and not transforms, as a non-uniformly scaled bone shears the bones below it.
// Only the bones that the LOD removes are posed, since the pose of a bone that stays is applied again by skinning.
// Returns nothing if the LOD has no bake pose or removes no bones.
static TArray<FMatrix> ComputeBakePoseTransforms(USkeletalMesh& SkeletalMesh, const int32 LODIndex)
{
	TArray<FMatrix> RelativeToRefPoseTransforms;

	const UAnimSequence* BakePoseAnim = SkeletalMesh.GetBakePose(LODIndex);
	if (!BakePoseAnim)
	{
		return RelativeToRefPoseTransforms;
	}

	TMap<FBoneIndexType, FBoneIndexType> BonesToRemove;
	IMeshBoneReduction* MeshBoneReduction = FModuleManager::Get().LoadModuleChecked<IMeshBoneReductionModule>("MeshBoneReduction").GetMeshBoneReductionInterface();
	if (!MeshBoneReduction || !MeshBoneReduction->GetBoneReductionData(&SkeletalMesh, LODIndex, BonesToRemove))
	{
		return RelativeToRefPoseTransforms;
	}

	FMemMark Mark(FMemStack::Get());

	const FReferenceSkeleton& RefSkeleton = SkeletalMesh.GetRefSkeleton();
	const int32 NumBones = RefSkeleton.GetNum();

	// The component space retarget base pose, which is the same as the ref pose unless it was edited.
	TArray<FTransform> ComponentSpaceRefPose;
	FAnimationRuntime::FillUpComponentSpaceTransforms(RefSkeleton, RefSkeleton.GetRefBonePose(), ComponentSpaceRefPose);

	TArray<FBoneIndexType> RequiredBoneIndices;
	RequiredBoneIndices.SetNumUninitialized(NumBones);
	for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
	{
		RequiredBoneIndices[BoneIndex] = static_cast<FBoneIndexType>(BoneIndex);
	}

	FBoneContainer RequiredBones(RequiredBoneIndices, UE::Anim::ECurveFilterMode::DisallowAll, SkeletalMesh);
	RequiredBones.SetUseRAWData(true);

	FCompactPose Pose;
	Pose.SetBoneContainer(&RequiredBones);
	Pose.ResetToRefPose();

	FBlendedCurve Curve;
	Curve.InitFrom(RequiredBones);
	UE::Anim::FStackAttributeContainer Attributes;
	FAnimationPoseData AnimationPoseData(Pose, Curve, Attributes);

	const USkeleton* Skeleton = SkeletalMesh.GetSkeleton();
	const FName RetargetSource = Skeleton->GetRetargetSourceForMesh(&SkeletalMesh);
	UE::Anim::BuildPoseFromModel(BakePoseAnim->GetDataModel(), AnimationPoseData, 0.0, EAnimInterpolationType::Step, RetargetSource, Skeleton->GetRefLocalPoses(RetargetSource));

	TArray<FMatrix> ComponentSpaceBakePose;
	ComponentSpaceBakePose.SetNumUninitialized(NumBones);
	RelativeToRefPoseTransforms.SetNumUninitialized(NumBones);
	for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
	{
		const FMatrix ComponentSpaceRefMatrix = ComponentSpaceRefPose[BoneIndex].ToMatrixWithScale();
		if (BonesToRemove.Contains(static_cast<FBoneIndexType>(BoneIndex)))
		{
			ComponentSpaceBakePose[BoneIndex] = Pose[FCompactPoseBoneIndex(BoneIndex)].ToMatrixWithScale();

			const int32 ParentIndex = RefSkeleton.GetParentIndex(BoneIndex);
			if (ParentIndex != INDEX_NONE)
			{
				ComponentSpaceBakePose[BoneIndex] *= ComponentSpaceBakePose[ParentIndex];
			}
		}
		else
		{
			ComponentSpaceBakePose[BoneIndex] = ComponentSpaceRefMatrix;
		}

		RelativeToRefPoseTransforms[BoneIndex] = ComponentSpaceRefMatrix.Inverse() * ComponentSpaceBakePose[BoneIndex];
	}

	return RelativeToRefPoseTransforms;
}

// The bones of a mesh description don't have to be in the order of the ref skeleton, or be all of them.
static TArray<FMatrix> MapBakePoseTransformsToMeshBones(const FMeshDescription& Mesh, const FReferenceSkeleton& RefSkeleton, TConstArrayView<FMatrix> RefSkeletonTransforms)
{
	TArray<FMatrix> MeshBoneTransforms;

	const FSkeletalMeshConstAttributes Attributes(Mesh);
	if (RefSkeletonTransforms.IsEmpty() || !Attributes.HasBones())
	{
		return MeshBoneTransforms;
	}

	const FSkeletalMeshConstAttributes::FBoneNameAttributesConstRef BoneNames = Attributes.GetBoneNames();
	MeshBoneTransforms.Init(FMatrix::Identity, Attributes.Bones().GetArraySize());
	for (const FBoneID BoneID : Attributes.Bones().GetElementIDs())
	{
		const int32 RefSkeletonBoneIndex = RefSkeleton.FindRawBoneIndex(BoneNames.Get(BoneID));
		if (RefSkeletonTransforms.IsValidIndex(RefSkeletonBoneIndex))
		{
			MeshBoneTransforms[BoneID.GetValue()] = RefSkeletonTransforms[RefSkeletonBoneIndex];
		}
	}

	return MeshBoneTransforms;
}

// Whether a LOD that is built from its own mesh description is reduced in place depends on how large that mesh is.
// This only rules the reduction out. Whether the mesh is large enough to reduce is decided by the reducer, which counts its render vertices.
static void UpdateInPlaceReduction(FLODBuildState& State, const int32 LODIndex, const IMeshReduction* MeshReduction)
{
	check(State.Kind == ELODBuildKind::Source && State.SourceMesh);

	// A vertex instance shared across polygon groups can produce a render vertex in each section, so
	// VertexInstances().Num() is not an upper bound on render vertices; Triangles().Num() * 3 is.
	State.SourceVertexCount = static_cast<uint32>(State.SourceMesh->VertexInstances().Num());
	State.SourceTriangleCount = static_cast<uint32>(State.SourceMesh->Triangles().Num());

	const uint32 MaxPossibleRenderVertices = static_cast<uint32>(FMath::Min<int64>(
		static_cast<int64>(State.SourceTriangleCount) * 3,
		MAX_uint32));

	State.bReduce = MeshReduction
		&& State.BaseLODIndex == LODIndex
		&& MeshReduction->IsReductionActive(State.ReductionSettings, MaxPossibleRenderVertices, State.SourceTriangleCount);
}

// Decides how each LOD is built and gathers what its tasks need.
static void InitLODBuildStates(USkeletalMesh& SkeletalMesh, const ITargetPlatform* TargetPlatform, const IMeshReduction* MeshReduction, TArray<FLODBuildState>& OutStates)
{
	const FSkeletalMeshModel* SkeletalMeshModel = SkeletalMesh.GetImportedModel();
	const int32 NumLODs = SkeletalMeshModel->LODModels.Num();
	const FString PackagePath = SkeletalMesh.GetPackage()->GetPathName();

	OutStates.SetNum(NumLODs);
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		FLODBuildState& State = OutStates[LODIndex];

		const FSkeletalMeshLODInfo* LODInfo = SkeletalMesh.GetLODInfo(LODIndex);
		if (!LODInfo)
		{
			continue;
		}

		State.MeshPath = FString::Printf(TEXT("%s (LOD %d)"), *PackagePath, LODIndex);
		State.ReductionSettings = LODInfo->ReductionSettings;
		if (const USkeletalMeshLODSettings* LODSettings = SkeletalMesh.GetLODSettings())
		{
			if (LODIndex < LODSettings->GetNumberOfSettings())
			{
				State.ReductionSettings = LODSettings->GetSettingsForLODLevel(LODIndex).GetReductionSettings();
			}
		}

		const FMeshDescription* OwnMesh = SkeletalMesh.HasMeshDescription(LODIndex) ? SkeletalMesh.GetMeshDescription(LODIndex) : nullptr;

		State.BaseLODIndex = 0;
		const int32 RequestedBaseLODIndex = State.ReductionSettings.BaseLOD;
		if (RequestedBaseLODIndex > 0)
		{
			if (RequestedBaseLODIndex > LODIndex)
			{
				UE_LOGF(LogSkeletalMeshBuilder, Warning, "%ls: Base LOD %d is not a LOD that comes before this one. Using LOD 0 instead.", *State.MeshPath, RequestedBaseLODIndex);
			}
			else if (RequestedBaseLODIndex == LODIndex && !OwnMesh)
			{
				UE_LOGF(LogSkeletalMeshBuilder, Warning, "%ls: The LOD can't be reduced from itself, because it has no mesh description. Using LOD 0 instead.", *State.MeshPath);
			}
			else
			{
				State.BaseLODIndex = RequestedBaseLODIndex;
			}
		}

		// A LOD that was generated before stays generated, even when its settings no longer reduce anything.
		const bool bIsGenerated = State.BaseLODIndex < LODIndex
			&& MeshReduction
			&& (LODInfo->bHasBeenSimplified || MeshReduction->IsReductionActive(State.ReductionSettings, MAX_uint32, MAX_uint32));

		if (bIsGenerated)
		{
			if (OutStates[State.BaseLODIndex].Kind == ELODBuildKind::Keep)
			{
				UE_LOGF(LogSkeletalMeshBuilder, Warning, "%ls: The LOD can't be generated, because base LOD %d has no mesh description to reduce.", *State.MeshPath, State.BaseLODIndex);
				continue;
			}

			State.Kind = ELODBuildKind::Generated;
			State.bReduce = true;
			OutStates[State.BaseLODIndex].bIsBaseOfGeneratedLOD = true;
		}
		else if (OwnMesh)
		{
			State.Kind = ELODBuildKind::Source;
			State.SourceMesh = OwnMesh;
			UpdateInPlaceReduction(State, LODIndex, MeshReduction);
		}
		else
		{
			continue;
		}

		const bool bGenerated = State.Kind == ELODBuildKind::Generated;

		State.bRemapMorphTargets = State.ReductionSettings.bRemapMorphTargets;
		State.WeightOfPrioritization = LODInfo->WeightOfPrioritization;

		for (const FBoneReference& BoneReference : LODInfo->BonesToRemove)
		{
			if (!BoneReference.BoneName.IsNone())
			{
				State.BonesToRemove.AddUnique(BoneReference.BoneName);
			}
		}
		for (const FBoneReference& BoneReference : LODInfo->BonesToPrioritize)
		{
			if (!BoneReference.BoneName.IsNone())
			{
				State.BonesToPrioritize.AddUnique(BoneReference.BoneName);
			}
		}
		for (const FSectionReference& SectionReference : LODInfo->SectionsToPrioritize)
		{
			State.SectionsToPrioritize.AddUnique(SectionReference.SectionIndex);
		}

		// Sections that are disabled, or that are only meant for the LODs before this one, are left out of a reduced mesh.
		const FSkeletalMeshLODModel& ReducedFromLODModel = SkeletalMeshModel->LODModels[bGenerated ? State.BaseLODIndex : LODIndex];
		for (const TPair<int32, FSkelMeshSourceSectionUserData>& UserSectionData : ReducedFromLODModel.UserSectionsData)
		{
			const int32 GenerateUpToLODIndex = UserSectionData.Value.GenerateUpToLodIndex;
			if (UserSectionData.Value.bDisabled || (GenerateUpToLODIndex != INDEX_NONE && GenerateUpToLODIndex < LODIndex))
			{
				State.SectionsToExclude.Add(UserSectionData.Key);
			}
		}

		State.BakePoseTransforms = ComputeBakePoseTransforms(SkeletalMesh, LODIndex);

		State.BuildOptions.FillOptions(LODInfo->BuildSettings);
		State.BuildOptions.TargetPlatform = TargetPlatform;

		// Retain polygon wireframe outlines, if any, when building the mesh
		State.BuildOptions.bKeepPolygons = SkeletalMesh.GetBuildVersion() >= ESkeletalMeshBuildVersion::PolygonWireframe;

		if (bGenerated)
		{
			// The build settings of a generated LOD apply to a mesh description it doesn't have. Its normals and tangents come out of the reduction.
			State.BuildOptions.bComputeNormals = false;
			State.BuildOptions.bComputeTangents = false;
		}

		// Use each LOD's own vertex attribute definitions so they match what FSkeletalMeshLODRenderData::BuildFromLODModel checks.
		State.VertexAttributeInfos = &SkeletalMesh.GetSourceModel(LODIndex).VertexAttributes;

		UE_LOGF(LogSkeletalMeshBuilder, Verbose, "%ls: %ls, base LOD %d, %ls, %d bones to remove, %d sections left out.",
			*State.MeshPath,
			bGenerated ? TEXT("Generated") : TEXT("Built from its mesh description"),
			State.BaseLODIndex,
			State.bReduce ? TEXT("reduced") : TEXT("not reduced"),
			State.BonesToRemove.Num(),
			State.SectionsToExclude.Num());
	}

	// The mesh description of a LOD that other LODs are generated from can be read by several tasks at once. Reading it builds
	// its indexers when they are out of date, which is not safe to do from more than one thread, so they are built here.
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		const FLODBuildState& State = OutStates[LODIndex];
		if (State.Kind == ELODBuildKind::Source && State.bIsBaseOfGeneratedLOD)
		{
			SkeletalMesh.GetMeshDescription(LODIndex)->BuildIndexers();
		}
	}
}

// Produces the mesh that the LOD model of a LOD is built from, reducing the mesh that the LOD is based on if it has to be.
// For a generated LOD, the mesh task of its base LOD has to be done.
static void BuildLODMesh(
	TArrayView<FLODBuildState> States,
	const int32 LODIndex,
	TConstArrayView<FSkeletalMaterial> Materials,
	const FReferenceSkeleton& RefSkeleton,
	const IMeshReduction* MeshReduction)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkeletalMeshBuilder::BuildLODMesh);

	FLODBuildState& State = States[LODIndex];
	const bool bGenerated = State.Kind == ELODBuildKind::Generated;

	const FMeshDescription* BaseMesh = bGenerated ? States[State.BaseLODIndex].ResultMesh : State.SourceMesh;
	if (!BaseMesh)
	{
		UE_LOGF(LogSkeletalMeshBuilder, Warning, "%ls: The LOD can't be generated, because base LOD %d has no mesh.", *State.MeshPath, State.BaseLODIndex);
		return;
	}

	if (bGenerated)
	{
		// Propagate the base LOD's morph-normal rebuild requirement: if the base mesh had its normals recomputed
		// before reduction, any carried-over morph-normal deltas are stale relative to those base normals.
		State.bMorphNormalsNeedRebuilding = States[State.BaseLODIndex].bMorphNormalsNeedRebuilding;

		// If the base LOD is itself a generated LOD, its surviving sections may differ from the previous build's
		// UserSectionsData keys. Match the surviving sections against the base LOD's PreviousSections (by material
		// order, matching RestoreGeneratedLODUserSectionsData) so SectionsToExclude resolves each key to the right
		// surviving section even when an earlier section disappeared from the base LOD.
		const TArray<FSectionPolygonGroups>& BaseSourceSections = States[State.BaseLODIndex].SourceSections;
		if (States[State.BaseLODIndex].Kind == ELODBuildKind::Generated)
		{
			State.SourceSections.Reset();
			for (const FSectionPolygonGroups& Section : BaseSourceSections)
			{
				FSectionPolygonGroups SurvivingSection;
				SurvivingSection.MaterialIndex = Section.MaterialIndex;
				for (const FPolygonGroupID PolygonGroupID : Section.PolygonGroupIDs)
				{
					if (BaseMesh->PolygonGroups().IsValid(PolygonGroupID) && HasSection(*BaseMesh, PolygonGroupID))
					{
						SurvivingSection.PolygonGroupIDs.Add(PolygonGroupID);
					}
				}
				if (!SurvivingSection.PolygonGroupIDs.IsEmpty())
				{
					State.SourceSections.Add(MoveTemp(SurvivingSection));
				}
			}

			const TArray<FPreviousSection>& BasePreviousSections = States[State.BaseLODIndex].PreviousSections;
			if (!BasePreviousSections.IsEmpty() && !State.SectionsToExclude.IsEmpty())
			{
				TMap<int32, int32> OrigKeyToSurvivingIdx;
				TBitArray<> UsedPrevious(false, BasePreviousSections.Num());
				for (int32 SurvivingIdx = 0; SurvivingIdx < State.SourceSections.Num(); ++SurvivingIdx)
				{
					const int32 MatIdx = State.SourceSections[SurvivingIdx].MaterialIndex;
					for (int32 PrevIdx = 0; PrevIdx < BasePreviousSections.Num(); ++PrevIdx)
					{
						const FPreviousSection& PrevSection = BasePreviousSections[PrevIdx];
						if (!PrevSection.bIsChunk && !UsedPrevious[PrevIdx] && PrevSection.MaterialIndex == MatIdx)
						{
							UsedPrevious[PrevIdx] = true;
							OrigKeyToSurvivingIdx.Add(PrevSection.OriginalDataSectionIndex, SurvivingIdx);
							break;
						}
					}
				}

				TArray<int32> RemappedExclusions;
				RemappedExclusions.Reserve(State.SectionsToExclude.Num());
				for (const int32 ExcludedKey : State.SectionsToExclude)
				{
					if (const int32* SurvivingIdx = OrigKeyToSurvivingIdx.Find(ExcludedKey))
					{
						RemappedExclusions.AddUnique(*SurvivingIdx);
					}
				}
				State.SectionsToExclude = MoveTemp(RemappedExclusions);
			}
		}
		else
		{
			State.SourceSections = BaseSourceSections;
		}
	}
	else
	{
		// The reducer counts the vertices that the build makes of a mesh, which depends on its normals and tangents. The vertex limits of
		// the reduction settings are meant for a mesh with the normals and tangents the build gives it, so those are computed before the
		// reducer sees the mesh instead of when its LOD model is built.
		if (State.bReduce || State.bIsBaseOfGeneratedLOD)
		{
			State.MeshWithBuiltNormals.Emplace(*BaseMesh);
			// Seed original source-model vertex and vertex-instance IDs before any compaction or reduction so
			// in-place reduced and generated (including chained) LODs still map back to this source mesh.
			// Skip for a reduced Nanite fallback mesh, whose element IDs are newly created rather than source-model IDs.
			if (!State.bIsNaniteFallback)
			{
				UE::SkeletalMeshBuilder::SeedSourceElementIDAttributes(State.MeshWithBuiltNormals->GetMutable());
			}
			EnsureMeshHasValidNormals(*State.MeshWithBuiltNormals, State.MeshPath, State.BuildOptions, State.bMorphNormalsNeedRebuilding);

			// The mesh is read by the task that builds the LOD model of this LOD and by the tasks of the LODs generated from it, all at once.
			State.MeshWithBuiltNormals->BuildIndexers();
			BaseMesh = &State.MeshWithBuiltNormals->Get();

			State.BuildOptions.bComputeNormals = false;
			State.BuildOptions.bComputeTangents = false;
		}

		// Computing the normals can renumber the polygon groups, by compacting the mesh, so the sections are taken from the mesh that is used from here on.
		State.SourceSections = GetSectionPolygonGroups(*BaseMesh, Materials, LODIndex == 0 ? ESectionMaterialSource::SlotName : ESectionMaterialSource::PolygonGroupIndex);
	}

	if (State.bReduce)
	{
		const auto GetSectionPolygonGroupIDs = [&State](TConstArrayView<int32> SectionIndices)
		{
			TArray<FPolygonGroupID> PolygonGroupIDs;
			for (const int32 SectionIndex : SectionIndices)
			{
				if (State.SourceSections.IsValidIndex(SectionIndex))
				{
					PolygonGroupIDs.Append(State.SourceSections[SectionIndex].PolygonGroupIDs);
				}
			}
			return PolygonGroupIDs;
		};

		const TArray<FMatrix> BakePoseBoneTransforms = MapBakePoseTransformsToMeshBones(*BaseMesh, RefSkeleton, State.BakePoseTransforms);
		const TArray<FPolygonGroupID> PolygonGroupsToPrioritize = GetSectionPolygonGroupIDs(State.SectionsToPrioritize);
		const TArray<FPolygonGroupID> PolygonGroupsToExclude = GetSectionPolygonGroupIDs(State.SectionsToExclude);

		FSkeletalMeshDescriptionReductionParams Params;
		Params.InfluenceTransfer = State.ReductionSettings.bInterpolateSkinWeights ? ESkeletalMeshReductionInfluenceTransfer::Interpolated : ESkeletalMeshReductionInfluenceTransfer::NearestVertex;
		Params.BakePoseBoneTransforms = BakePoseBoneTransforms;
		Params.BonesToPrioritize = State.BonesToPrioritize;
		Params.PolygonGroupsToPrioritize = PolygonGroupsToPrioritize;
		Params.WeightOfPrioritization = State.WeightOfPrioritization;
		Params.PolygonGroupsToExclude = PolygonGroupsToExclude;
		Params.BonesToRemove = State.BonesToRemove;
		Params.OverlappingThresholds = State.BuildOptions.OverlappingThresholds;
		// The mesh has the normals and tangents it is built with by now. What is still invalid are the corners of degenerate triangles,
		// which the build leaves that way, and computing them again for the reducer would replace those of the whole mesh.
		Params.bRepairInvalidNormalsAndTangents = false;
		// A LOD is only reduced in place when its settings ask for fewer vertices or triangles than it has, which is for the reducer to say.
		Params.bRequireActiveReduction = !bGenerated;
		Params.MeshName = State.MeshPath;

		FSkeletalMeshDescriptionReductionResult Result;
		if (!MeshReduction->ReduceSkeletalMeshDescription(State.ChangedMesh, *BaseMesh, State.ReductionSettings, Params, &Result))
		{
			UE_LOGF(LogSkeletalMeshBuilder, Warning, "%ls: The mesh could not be reduced. The LOD is built from the unreduced mesh instead.", *State.MeshPath);
		}
		else if (bGenerated || Result.bGeometryWasReduced)
		{
			State.SourceVertexCount = Result.NumSourceVertices;
			State.SourceTriangleCount = Result.NumSourceTriangles;
			// If morph remapping is disabled for this generated LOD, strip morph target attributes from its ResultMesh
			// so dependent LODs generated from this LOD do not inherit morph targets that this LOD opted out of.
			if (bGenerated && !State.bRemapMorphTargets)
			{
				FSkeletalMeshAttributes ChangedAttrs(State.ChangedMesh);
				for (const FName MorphName : ChangedAttrs.GetMorphTargetNames())
				{
					ChangedAttrs.UnregisterMorphTargetAttribute(MorphName);
				}
			}
			State.ChangedMesh.BuildIndexers();
			State.ResultMesh = &State.ChangedMesh;
			State.bMeshWasReduced = true;
			return;
		}
	}

	const bool bStripMorphTargets = bGenerated && !State.bRemapMorphTargets && !FSkeletalMeshConstAttributes(*BaseMesh).GetMorphTargetNames().IsEmpty();
	if (State.BonesToRemove.IsEmpty() && !bStripMorphTargets)
	{
		State.ResultMesh = BaseMesh;
	}
	else
	{
		State.ChangedMesh = *BaseMesh;

		if (bStripMorphTargets)
		{
			FSkeletalMeshAttributes ChangedAttrs(State.ChangedMesh);
			for (const FName MorphName : ChangedAttrs.GetMorphTargetNames())
			{
				ChangedAttrs.UnregisterMorphTargetAttribute(MorphName);
			}
		}

		if (!State.BonesToRemove.IsEmpty())
		{
			// Apply bake-pose transforms for removed bones before remapping their weights to ancestors, matching the reduction path.
			if (!State.BakePoseTransforms.IsEmpty())
			{
			const TArray<FMatrix> BakePoseBoneTransforms = MapBakePoseTransformsToMeshBones(State.ChangedMesh, RefSkeleton, State.BakePoseTransforms);
			if (!BakePoseBoneTransforms.IsEmpty())
			{
				FSkeletalMeshAttributes Attributes(State.ChangedMesh);
				const FSkinWeightsVertexAttributesRef SkinWeights = Attributes.GetVertexSkinWeights();
				if (SkinWeights.IsValid())
				{
					TVertexAttributesRef<FVector3f> Positions = State.ChangedMesh.GetVertexPositions();
					TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
					TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();

					TArray<TVertexAttributesRef<FVector3f>> MorphPositionDeltaAttrs;
					TArray<TVertexInstanceAttributesRef<FVector3f>> MorphNormalDeltaAttrs;
					for (const FName MorphName : Attributes.GetMorphTargetNames())
					{
						TVertexAttributesRef<FVector3f> MorphPosDelta = Attributes.GetVertexMorphPositionDelta(MorphName);
						if (MorphPosDelta.IsValid())
						{
							MorphPositionDeltaAttrs.Add(MorphPosDelta);
						}
						if (Attributes.HasMorphTargetNormalsAttribute(MorphName))
						{
							TVertexInstanceAttributesRef<FVector3f> MorphNormDelta = Attributes.GetVertexInstanceMorphNormalDelta(MorphName);
							if (MorphNormDelta.IsValid())
							{
								MorphNormalDeltaAttrs.Add(MorphNormDelta);
							}
						}
					}

					for (const FVertexID VertexID : State.ChangedMesh.Vertices().GetElementIDs())
					{
						const FVertexBoneWeights BoneWeights = SkinWeights.Get(VertexID);
						if (BoneWeights.Num() == 0)
						{
							continue;
						}

						FMatrix BlendMatrix(ForceInitToZero);
						float TotalWeight = 0.0f;
						for (const UE::AnimationCore::FBoneWeight BW : BoneWeights)
						{
							const int32 BoneIdx = BW.GetBoneIndex();
							const float Weight = BW.GetWeight();
							if (Weight > 0.0f && BakePoseBoneTransforms.IsValidIndex(BoneIdx))
							{
								BlendMatrix += BakePoseBoneTransforms[BoneIdx] * Weight;
								TotalWeight += Weight;
							}
						}
						if (TotalWeight <= 0.0f)
						{
							continue;
						}
						if (!FMath::IsNearlyEqual(TotalWeight, 1.0f))
						{
							BlendMatrix *= (1.0f / TotalWeight);
						}

						const FMatrix44f BlendMatrix44f(BlendMatrix);
						Positions[VertexID] = BlendMatrix44f.TransformPosition(Positions[VertexID]);
						for (TVertexAttributesRef<FVector3f>& MorphPosDelta : MorphPositionDeltaAttrs)
						{
							MorphPosDelta[VertexID] = BlendMatrix44f.TransformVector(MorphPosDelta[VertexID]);
						}

						const FMatrix44f NormalMatrix = BlendMatrix44f.Inverse().GetTransposed();
						for (const FVertexInstanceID VertexInstanceID : State.ChangedMesh.GetVertexVertexInstanceIDs(VertexID))
						{
							if (Normals.IsValid())
							{
								const FVector3f BaseNormal = Normals[VertexInstanceID];
								const FVector3f BakedBaseNormal = NormalMatrix.TransformVector(BaseNormal).GetSafeNormal();
								for (TVertexInstanceAttributesRef<FVector3f>& MorphNormDelta : MorphNormalDeltaAttrs)
								{
									const FVector3f Delta = MorphNormDelta[VertexInstanceID];
									if (!Delta.IsZero())
									{
										const FVector3f BakedMorphedNormal = NormalMatrix.TransformVector(BaseNormal + Delta).GetSafeNormal();
										MorphNormDelta[VertexInstanceID] = BakedMorphedNormal - BakedBaseNormal;
									}
								}
								Normals[VertexInstanceID] = BakedBaseNormal;
							}
							if (Tangents.IsValid())
							{
								Tangents[VertexInstanceID] = BlendMatrix44f.TransformVector(Tangents[VertexInstanceID]).GetSafeNormal();
							}
						}
					}
				}
			}
		}

			FSkeletalMeshOperations::RemoveBones(State.ChangedMesh, State.BonesToRemove, UE::AnimationCore::FBoneWeightsSettings());
		}

		State.ChangedMesh.BuildIndexers();
		State.ResultMesh = &State.ChangedMesh;
	}
}

// Builds the LOD model of a LOD from the mesh that its mesh task produced.
static void BuildLODModelFromLODMesh(
	FLODBuildState& State,
	const int32 LODIndex,
	FSkeletalMeshLODModel& OutLODModel,
	TConstArrayView<FName> InMorphTargetNames,
	TConstArrayView<FSkeletalMaterial> Materials,
	const FReferenceSkeleton& RefSkeleton)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkeletalMeshBuilder::BuildLODModelFromLODMesh);

	if (!State.ResultMesh)
	{
		return;
	}

	if (State.bLODModelIsBuilt)
	{
		State.bLODModelBuildSucceeded = true;
		return;
	}

	IMeshUtilities::MeshBuildOptions BuildOptions = State.BuildOptions;
	if (State.ResultMesh->VertexInstances().GetArraySize() >= 100000 * 3)
	{
		// Just like static mesh, we disable cache optimization on very high poly
		// meshes because they are likely not for game rendering, or they are intended
		// for rendering with Nanite.
		BuildOptions.bCacheOptimize = false;
	}

	// A LOD that is reduced in place keeps the morph targets that were authored for it. A generated LOD only has the ones of its base LOD.
	EMorphTargetSource MorphTargetSource = EMorphTargetSource::Authored;
	if (State.Kind == ELODBuildKind::Generated)
	{
		MorphTargetSource = State.bRemapMorphTargets ? EMorphTargetSource::GeneratedByReduction : EMorphTargetSource::None;
	}

	// The user section data of a LOD that is reduced in place is keyed by the sections of its unreduced mesh. A generated LOD has
	// its own user section data, keyed by the sections it ends up with, and not the one of the LOD it was reduced from.
	const ESectionNumbering SectionNumbering = State.Kind == ELODBuildKind::Generated ? ESectionNumbering::BuiltMesh : ESectionNumbering::SourceMesh;

	State.bLODModelBuildSucceeded = BuildSkeletalMesh(
		OutLODModel,
		InMorphTargetNames,
		State.MeshPath,
		LODIndex,
		*State.ResultMesh,
		Materials,
		RefSkeleton,
		*State.VertexAttributeInfos,
		BuildOptions,
		State.SourceSections,
		SectionNumbering,
		MorphTargetSource,
		State.bMorphNormalsNeedRebuilding,
		State.BonesToRemove);
}

// The user section data of a generated LOD is keyed by the sections that the LOD had when the data was set. When the LOD is
// built again it can end up with other sections, for example when a section of its base LOD was disabled in the meantime.
// This moves the user section data to the sections that have the materials it was set for. If the LOD now has fewer sections
// than it has user section data for, all of that data is kept as it was, and the sections are keyed past the ones that are
// gone instead. This matches what the reduction of a LOD model does for a LOD that is not built from mesh descriptions.
static void RestoreGeneratedLODUserSectionsData(TConstArrayView<FPreviousSection> PreviousSections, FSkeletalMeshLODModel& LODModel)
{
	if (PreviousSections.IsEmpty())
	{
		return;
	}

	TMap<int32, FSkelMeshSourceSectionUserData> PreviousUserSectionsData = MoveTemp(LODModel.UserSectionsData);
	LODModel.UserSectionsData.Reset();

	// For each previous section, the section that took over its user section data.
	TArray<int32> MatchedSectionIndices;
	MatchedSectionIndices.Init(INDEX_NONE, PreviousSections.Num());

	for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
	{
		const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
		if (Section.ChunkedParentSectionIndex != INDEX_NONE)
		{
			continue;
		}
		FSkelMeshSourceSectionUserData& UserSectionData = FSkelMeshSourceSectionUserData::GetSourceSectionUserData(LODModel.UserSectionsData, Section);

		for (int32 PreviousSectionIndex = 0; PreviousSectionIndex < PreviousSections.Num(); ++PreviousSectionIndex)
		{
			const FPreviousSection& PreviousSection = PreviousSections[PreviousSectionIndex];
			if (PreviousSection.bIsChunk || MatchedSectionIndices[PreviousSectionIndex] != INDEX_NONE || PreviousSection.MaterialIndex != Section.MaterialIndex)
			{
				continue;
			}

			if (const FSkelMeshSourceSectionUserData* PreviousUserSectionData = PreviousUserSectionsData.Find(PreviousSection.OriginalDataSectionIndex))
			{
				UserSectionData = *PreviousUserSectionData;
				MatchedSectionIndices[PreviousSectionIndex] = SectionIndex;
				break;
			}
		}
	}

	// Only return early if every previous non-chunk section with user data was matched by a rebuilt section.
	bool bAllPreviousSectionsMatched = true;
	for (int32 PreviousSectionIndex = 0; PreviousSectionIndex < PreviousSections.Num(); ++PreviousSectionIndex)
	{
		const FPreviousSection& PreviousSection = PreviousSections[PreviousSectionIndex];
		if (!PreviousSection.bIsChunk
			&& MatchedSectionIndices[PreviousSectionIndex] == INDEX_NONE
			&& PreviousUserSectionsData.Contains(PreviousSection.OriginalDataSectionIndex))
		{
			bAllPreviousSectionsMatched = false;
			break;
		}
	}
	if (bAllPreviousSectionsMatched && LODModel.UserSectionsData.Num() >= PreviousUserSectionsData.Num())
	{
		return;
	}

	TBitArray<> MatchedRebuiltSections(false, LODModel.Sections.Num());
	int32 MaxAssignedOriginalIndex = -1;
	for (int32 PreviousSectionIndex = 0; PreviousSectionIndex < PreviousSections.Num(); ++PreviousSectionIndex)
	{
		if (PreviousSections[PreviousSectionIndex].bIsChunk)
		{
			continue;
		}

		const int32 MatchedSectionIndex = MatchedSectionIndices[PreviousSectionIndex];
		if (MatchedSectionIndex != INDEX_NONE)
		{
			LODModel.Sections[MatchedSectionIndex].OriginalDataSectionIndex = PreviousSections[PreviousSectionIndex].OriginalDataSectionIndex;
			MatchedRebuiltSections[MatchedSectionIndex] = true;
			MaxAssignedOriginalIndex = FMath::Max(MaxAssignedOriginalIndex, LODModel.Sections[MatchedSectionIndex].OriginalDataSectionIndex);
		}
	}

	// Ensure any newly introduced, unmatched non-chunk section receives a unique OriginalDataSectionIndex
	// past all previous/shifted keys so it does not collide with a matched section.
	for (const TPair<int32, FSkelMeshSourceSectionUserData>& Pair : PreviousUserSectionsData)
	{
		MaxAssignedOriginalIndex = FMath::Max(MaxAssignedOriginalIndex, Pair.Key);
	}
	for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
	{
		FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
		if (Section.ChunkedParentSectionIndex == INDEX_NONE && !MatchedRebuiltSections[SectionIndex])
		{
			Section.OriginalDataSectionIndex = ++MaxAssignedOriginalIndex;
		}
	}

	for (FSkelMeshSection& Section : LODModel.Sections)
	{
		if (LODModel.Sections.IsValidIndex(Section.ChunkedParentSectionIndex))
		{
			Section.OriginalDataSectionIndex = LODModel.Sections[Section.ChunkedParentSectionIndex].OriginalDataSectionIndex;
		}
	}

	LODModel.UserSectionsData = MoveTemp(PreviousUserSectionsData);
}

// Builds the Nanite data of the mesh from LOD 0. If Nanite produces a fallback mesh, that takes the place of the mesh description of LOD 0.
static bool BuildNaniteFromLOD0(
	FScopedSlowTask& SlowTask,
	FSkeletalMeshRenderData& OutRenderData,
	USkeletalMesh* SkeletalMesh,
	const ITargetPlatform* TargetPlatform,
	const bool bBuildNaniteResources,
	const bool bBuildNaniteFallback,
	FLODBuildState& InOutState,
	FMeshDescription& OutFallbackMesh,
	Nanite::FMeshDataSectionArray& OutFallbackMeshSections)
{
	constexpr int32 LODIndex = 0;
	constexpr bool bRegenDepLODs = false;
	const FSkeletalMeshBuildParameters BuildParameters(SkeletalMesh, TargetPlatform, LODIndex, bRegenDepLODs);

	if (bBuildNaniteFallback)
	{
		{
			SkeletalMeshBuilderPrivate::FContext NaniteContext(
				BuildParameters,
				InOutState.SourceMesh,
				&OutFallbackMesh,
				bBuildNaniteResources,
				bBuildNaniteFallback,
				{},
				OutRenderData.GetUnifiedBoneMap()
			);
			check(NaniteContext.IsNaniteBuildEnabled());

			NaniteContext.BuildLODModel();

			if (!BuildNanite(SlowTask, NaniteContext, OutRenderData))
			{
				return false;
			}

			OutFallbackMeshSections = MoveTemp(NaniteContext.NaniteFallbackMeshSections);
		}

		// Only made for the build options that a fallback mesh is built with.
		const SkeletalMeshBuilderPrivate::FContext FallbackContext(
			BuildParameters,
			&OutFallbackMesh,
			nullptr /* FallbackMeshDescription */,
			false /* bBuildNanite */,
			false /* bBuildNaniteFallback */,
			Nanite::FMeshDataSectionArray(OutFallbackMeshSections),
			OutRenderData.GetUnifiedBoneMap()
		);

		// The fallback mesh takes the place of a mesh description that had its indexers built for the tasks that share it.
		OutFallbackMesh.BuildIndexers();

		// Nanite fallback mesh generation registers alternate skin weight profiles on OutFallbackMesh but leaves their
		// weights empty, and builds bones in reference-skeleton order. Transfer each alternate profile from the source
		// mesh description with a source-bone-to-ref-skeleton mapping so bone IDs match.
		// OutFallbackMesh intentionally omits morph targets and custom vertex attributes (matching the legacy fallback
		// mesh description path, which only transfers skin weights onto the simplified Nanite fallback geometry).
		if (InOutState.SourceMesh)
		{
			const FSkeletalMeshConstAttributes SourceAttrs(*InOutState.SourceMesh);
			constexpr bool bUserDefinedOnly = true;
			const TArray<FName> AlternateProfiles = SourceAttrs.GetSkinWeightProfileNames(bUserDefinedOnly);
			if (!AlternateProfiles.IsEmpty())
			{
				TMap<int32, int32> SourceToTargetBoneMap;
				const TMap<int32, int32>* BoneMapPtr = nullptr;
				if (SourceAttrs.HasBones() && SourceAttrs.GetBoneNames().IsValid() && SourceAttrs.GetNumBones() > 0)
				{
					TArray<int32> MeshBoneToRefSkelBone;
					FSkeletalMeshOperations::ComputeBoneMapping(
						*InOutState.SourceMesh,
						SkeletalMesh->GetRefSkeleton().GetRawRefBoneNames(),
						MeshBoneToRefSkelBone);

					SourceToTargetBoneMap.Reserve(SourceAttrs.GetNumBones());
					for (int32 BoneIndex = 0; BoneIndex < MeshBoneToRefSkelBone.Num(); ++BoneIndex)
					{
						if (MeshBoneToRefSkelBone[BoneIndex] != INDEX_NONE)
						{
							SourceToTargetBoneMap.Add(BoneIndex, MeshBoneToRefSkelBone[BoneIndex]);
						}
					}
					BoneMapPtr = &SourceToTargetBoneMap;
				}

				for (const FName ProfileName : AlternateProfiles)
				{
					FSkeletalMeshOperations::CopySkinWeightAttributeFromMesh(
						*InOutState.SourceMesh,
						OutFallbackMesh,
						ProfileName,
						ProfileName,
						BoneMapPtr);
				}
			}
		}

		InOutState.BuildOptions = FallbackContext.Options;
		InOutState.SourceMesh = &OutFallbackMesh;
		InOutState.bIsNaniteFallback = true;
	}
	else
	{
		SkeletalMeshBuilderPrivate::FContext Context(
			BuildParameters,
			InOutState.SourceMesh,
			nullptr /* FallbackMeshDescription */,
			bBuildNaniteResources,
			false /* bBuildNaniteFallback */,
			{},
			OutRenderData.GetUnifiedBoneMap()
		);

		Context.BuildLODModel();

		if (!BuildNanite(SlowTask, Context, OutRenderData))
		{
			return false;
		}

		InOutState.BuildOptions = Context.Options;
		InOutState.bLODModelIsBuilt = true;

		// A UV channel generated for the Nanite deformation atlas has to reach the LODs generated from this one: they continue from
		// the mesh that has it. Its elements keep the IDs of the mesh it was copied from.
		if (Context.NaniteDeformationMeshDescription)
		{
			OutFallbackMesh = MoveTemp(*Context.NaniteDeformationMeshDescription);
			OutFallbackMesh.BuildIndexers();
			InOutState.SourceMesh = &OutFallbackMesh;
		}
	}

	return true;
}

} // namespace UE::SkeletalMeshBuilder

bool FSkeletalMeshBuilder::BuildLODs(FSkeletalMeshRenderData& OutRenderData, USkeletalMesh* SkeletalMesh, const ITargetPlatform* TargetPlatform)
{
	using namespace UE::SkeletalMeshBuilder;

	TRACE_CPUPROFILER_EVENT_SCOPE(FSkeletalMeshBuilder::BuildLODs);

	check(SkeletalMesh);
	check(TargetPlatform);

	FSkeletalMeshModel* SkeletalMeshModel = SkeletalMesh->GetImportedModel();
	check(SkeletalMeshModel);
	const int32 NumLODs = SkeletalMeshModel->LODModels.Num();

	const IMeshReduction* MeshReduction = GetSkeletalMeshReduction();

	TArray<FLODBuildState> States;
	InitLODBuildStates(*SkeletalMesh, TargetPlatform, MeshReduction, States);

	const bool bIsAssembly = SkeletalMesh->IsNaniteAssembly();
	const bool bFallbackPotentiallyReduced = Nanite::IsFallbackPotentiallyReduced(SkeletalMesh);
	const bool bBuildNanite = SkeletalMesh->IsNaniteEnabled() && NumLODs > 0 && States[0].Kind == ELODBuildKind::Source;

	// See FSkeletalMeshBuilder::Build for when the Nanite resources can be left out.
	const bool bBuildNaniteResources = bBuildNanite && (DoesTargetPlatformSupportNanite(TargetPlatform) || bFallbackPotentiallyReduced);
	const bool bBuildNaniteFallback = bBuildNanite && bFallbackPotentiallyReduced;
	const bool bRunNaniteBuilder = bBuildNaniteResources || bBuildNaniteFallback;

	const float TaskTotal =
		1.0f /* LOD models */ +
		(bRunNaniteBuilder ? 1.0f : 0.0f) +
		(bRunNaniteBuilder && bIsAssembly ? 1.0f : 0.0f);

	FScopedSlowTask SlowTask(TaskTotal, LOCTEXT("BuildingSkeletalMeshLODs", "Building skeletal mesh LODs"));
	SlowTask.MakeDialog();

	// Prevent any PostEdit change during the build
	FScopedSkeletalMeshPostEditChange ScopedPostEditChange(SkeletalMesh, false, false);

	// Clothing is bound to the sections that are about to be replaced, and binding it is not safe to do from the tasks.
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		FLODBuildState& State = States[LODIndex];
		if (State.Kind != ELODBuildKind::Keep)
		{
			constexpr bool bBackupUnmappedBindings = true;
			FLODUtilities::UnbindClothingAndBackup(SkeletalMesh, State.ClothingBindings, LODIndex, bBackupUnmappedBindings);
		}

		if (State.Kind == ELODBuildKind::Generated || State.bReduce)
		{
			const FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(LODIndex);
			const TArray<FSkelMeshSection>& Sections = SkeletalMeshModel->LODModels[LODIndex].Sections;
			const TArray<FSkelMeshSection>* BaseSections = (State.Kind == ELODBuildKind::Generated && SkeletalMeshModel->LODModels.IsValidIndex(State.BaseLODIndex))
				? &SkeletalMeshModel->LODModels[State.BaseLODIndex].Sections
				: nullptr;

			// When BaseSections->Num() != Sections.Num(), count each base-LOD parent section's MaterialIndex so explicit
			// identity LODMaterialMap entries (MaterialIndex == MaterialMapOverride) whose material already comes from a
			// surviving base section are distinguished from legacy UE4 generated LODModels that stored an out-of-base
			// override in Section.MaterialIndex.
			TMap<int32, int32> RemainingBaseMaterialCounts;
			if (BaseSections && LODInfo && !LODInfo->LODMaterialMap.IsEmpty() && BaseSections->Num() != Sections.Num())
			{
				RemainingBaseMaterialCounts.Reserve(BaseSections->Num());
				for (const FSkelMeshSection& BaseSection : *BaseSections)
				{
					if (BaseSection.ChunkedParentSectionIndex == INDEX_NONE)
					{
						++RemainingBaseMaterialCounts.FindOrAdd(BaseSection.MaterialIndex, 0);
					}
				}
				for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
				{
					const FSkelMeshSection& Section = Sections[SectionIndex];
					if (Section.ChunkedParentSectionIndex != INDEX_NONE)
					{
						continue;
					}
					const int32 MaterialMapOverride = LODInfo->LODMaterialMap.IsValidIndex(SectionIndex) ? LODInfo->LODMaterialMap[SectionIndex] : INDEX_NONE;
					if (MaterialMapOverride == INDEX_NONE || Section.MaterialIndex != MaterialMapOverride)
					{
						if (int32* Count = RemainingBaseMaterialCounts.Find(Section.MaterialIndex); Count && *Count > 0)
						{
							--(*Count);
						}
					}
				}
			}

			State.PreviousSections.Reserve(Sections.Num());
			for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
			{
				const FSkelMeshSection& Section = Sections[SectionIndex];
				const int32 MaterialMapOverride = (LODInfo && LODInfo->LODMaterialMap.IsValidIndex(SectionIndex)) ? LODInfo->LODMaterialMap[SectionIndex] : INDEX_NONE;
				int32 MaterialIndex = Section.MaterialIndex;

				// Legacy assets whose LODMaterialMap was reconstructed from a serialized generated LODModel store the
				// overridden material index directly in Section.MaterialIndex instead of the base LOD's material index.
				if (BaseSections && MaterialMapOverride != INDEX_NONE && MaterialIndex == MaterialMapOverride)
				{
					if (Section.ChunkedParentSectionIndex != INDEX_NONE)
					{
						if (State.PreviousSections.IsValidIndex(Section.ChunkedParentSectionIndex))
						{
							MaterialIndex = State.PreviousSections[Section.ChunkedParentSectionIndex].MaterialIndex;
						}
					}
					else if (BaseSections->Num() == Sections.Num())
					{
						MaterialIndex = (*BaseSections)[SectionIndex].MaterialIndex;
					}
					else
					{
						int32* ExistingBaseCount = RemainingBaseMaterialCounts.Find(MaterialIndex);
						if (ExistingBaseCount && *ExistingBaseCount > 0)
						{
							--(*ExistingBaseCount);
						}
						else if (BaseSections->IsValidIndex(Section.OriginalDataSectionIndex))
						{
							const int32 CandidateMaterialIndex = (*BaseSections)[Section.OriginalDataSectionIndex].MaterialIndex;
							int32* CandidateCount = RemainingBaseMaterialCounts.Find(CandidateMaterialIndex);
							if (CandidateCount && *CandidateCount > 0)
							{
								MaterialIndex = CandidateMaterialIndex;
								--(*CandidateCount);
							}
							else
							{
								for (const FSkelMeshSection& BaseSection : *BaseSections)
								{
									if (BaseSection.ChunkedParentSectionIndex == INDEX_NONE)
									{
										if (int32* FallbackCount = RemainingBaseMaterialCounts.Find(BaseSection.MaterialIndex); FallbackCount && *FallbackCount > 0)
										{
											MaterialIndex = BaseSection.MaterialIndex;
											--(*FallbackCount);
											break;
										}
									}
								}
							}
						}
					}
				}

				FPreviousSection& PreviousSection = State.PreviousSections.AddDefaulted_GetRef();
				PreviousSection.MaterialIndex = MaterialIndex;
				PreviousSection.OriginalDataSectionIndex = Section.OriginalDataSectionIndex;
				PreviousSection.MaterialMapOverride = MaterialMapOverride;
				PreviousSection.bIsChunk = Section.ChunkedParentSectionIndex != INDEX_NONE;
			}
		}
	}

	const TConstArrayView<FName> MorphTargetNames = SkeletalMesh->GetMorphTargetNames();
	const TConstArrayView<FSkeletalMaterial> Materials = SkeletalMesh->GetMaterials();
	const FReferenceSkeleton& RefSkeleton = SkeletalMesh->GetRefSkeleton();

	SlowTask.EnterProgressFrame(1.0f, LOCTEXT("BuildingLODModels", "Building LOD models..."));

	// Each LOD has a task that produces its mesh, which waits for the mesh of the LOD it is generated from, and a task that
	// builds its LOD model from that mesh. LOD 0 also waits for Nanite, which is built on this thread while the LODs that
	// don't go back to LOD 0 are already being built.
	UE::Tasks::FTaskEvent NaniteBuiltEvent(UE_SOURCE_LOCATION);
	TArray<UE::Tasks::FTask> LODModelTasks;
	LODModelTasks.Reserve(NumLODs);
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		FLODBuildState& State = States[LODIndex];
		if (State.Kind == ELODBuildKind::Keep)
		{
			continue;
		}

		const auto BuildMesh = [StatesView = MakeArrayView(States), LODIndex, Materials, &RefSkeleton, MeshReduction]()
		{
			BuildLODMesh(StatesView, LODIndex, Materials, RefSkeleton, MeshReduction);
		};

		if (LODIndex == 0)
		{
			State.MeshTask = UE::Tasks::Launch(UE_SOURCE_LOCATION, CopyTemp(BuildMesh), UE::Tasks::Prerequisites(NaniteBuiltEvent));
		}
		else if (State.Kind == ELODBuildKind::Generated)
		{
			State.MeshTask = UE::Tasks::Launch(UE_SOURCE_LOCATION, CopyTemp(BuildMesh), UE::Tasks::Prerequisites(States[State.BaseLODIndex].MeshTask));
		}
		else
		{
			State.MeshTask = UE::Tasks::Launch(UE_SOURCE_LOCATION, CopyTemp(BuildMesh));
		}

		LODModelTasks.Add(UE::Tasks::Launch(
			UE_SOURCE_LOCATION,
			[&State, LODIndex, &LODModel = SkeletalMeshModel->LODModels[LODIndex], MorphTargetNames, Materials, &RefSkeleton]()
			{
				BuildLODModelFromLODMesh(State, LODIndex, LODModel, MorphTargetNames, Materials, RefSkeleton);
			},
			UE::Tasks::Prerequisites(State.MeshTask)));
	}

	bool bSucceeded = true;

	FMeshDescription NaniteFallbackMesh;
	Nanite::FMeshDataSectionArray NaniteFallbackMeshSections;
	if (bRunNaniteBuilder)
	{
		FLODBuildState& State = States[0];
		bSucceeded = BuildNaniteFromLOD0(SlowTask, OutRenderData, SkeletalMesh, TargetPlatform, bBuildNaniteResources, bBuildNaniteFallback, State, NaniteFallbackMesh, NaniteFallbackMeshSections);
		if (bSucceeded)
		{
			// The fallback mesh is not the size of the mesh description that the reduction was decided on.
			UpdateInPlaceReduction(State, 0, MeshReduction);
			State.bLODModelIsBuilt = State.bLODModelIsBuilt && !State.bReduce && State.BonesToRemove.IsEmpty();
		}
		else
		{
			// Prevent LOD 0 (and any LOD generated from it) from building against stale data on failure.
			State.SourceMesh = nullptr;
			State.bLODModelIsBuilt = false;
		}
	}

	NaniteBuiltEvent.Trigger();
	UE::Tasks::Wait(LODModelTasks);

	if (!bSucceeded)
	{
		// Restore clothing bindings that were unbound before the failed Nanite build.
		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			FLODBuildState& State = States[LODIndex];
			if (State.Kind != ELODBuildKind::Keep)
			{
				FLODUtilities::RestoreClothingFromBackup(SkeletalMesh, State.ClothingBindings, LODIndex);
				SkeletalMeshModel->LODModels[LODIndex].SyncronizeUserSectionsDataArray();
			}
		}
		return false;
	}

	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		FLODBuildState& State = States[LODIndex];
		FSkeletalMeshLODModel& LODModel = SkeletalMeshModel->LODModels[LODIndex];

		if (State.Kind == ELODBuildKind::Keep)
		{
			LODModel.SyncronizeUserSectionsDataArray();
			continue;
		}

		if (State.bLODModelBuildSucceeded)
		{
			const bool bSource = State.Kind == ELODBuildKind::Source;

			// Cache the vertex/triangle count in the InlineReductionCacheData so we can know if the LODModel need reduction or not.
			TArray<FInlineReductionCacheData>& InlineReductionCacheDatas = SkeletalMeshModel->InlineReductionCacheDatas;
			if (bSource && ensure(InlineReductionCacheDatas.IsValidIndex(LODIndex)))
			{
				if (State.bMeshWasReduced)
				{
					InlineReductionCacheDatas[LODIndex].SetCacheGeometryInfo(State.SourceVertexCount, State.SourceTriangleCount);
				}
				else
				{
					InlineReductionCacheDatas[LODIndex].SetCacheGeometryInfo(LODModel);
				}
			}

			if (LODIndex == 0)
			{
				AddEmptySectionsForMissingNaniteFallbackMaterials(LODModel, NaniteFallbackMeshSections);
			}

			if (State.Kind == ELODBuildKind::Generated)
			{
				RestoreGeneratedLODUserSectionsData(State.PreviousSections, LODModel);
			}

			// Re-Apply the user section changes, the UserSectionsData is map to original section and should match the built LODModel
			LODModel.SyncronizeUserSectionsDataArray();

			FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(LODIndex);
			check(LODInfo);
			if (bSource && !State.bMeshWasReduced)
			{
				LODInfo->bHasBeenSimplified = false;
			}
			else
			{
				// A LOD that is generated for the first time has the sections of its base LOD, or what the reduction left of them,
				// with the same material indices. Unless it has a material map of its own, it starts out with what the material
				// map of that LOD has for them.
				// If a simplified LOD already had a LODMaterialMap and is rebuilt (which can drop or reorder sections), remap its
				// existing entries to the surviving sections by matching MaterialIndex against PreviousSections so overrides stay
				// attached to the right sections.
				if (!bSource && !LODInfo->bHasBeenSimplified && LODInfo->LODMaterialMap.IsEmpty())
				{
					const FSkeletalMeshLODInfo* BaseLODInfo = SkeletalMesh->GetLODInfo(State.BaseLODIndex);
					const TArray<FSkelMeshSection>& BaseSections = SkeletalMeshModel->LODModels[State.BaseLODIndex].Sections;

					bool bHasMaterialOverride = false;
					LODInfo->LODMaterialMap.Init(INDEX_NONE, LODModel.Sections.Num());
					for (int32 SectionIndex = 0; BaseLODInfo && SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
					{
						const int32 MaterialIndex = LODModel.Sections[SectionIndex].MaterialIndex;
						const int32 BaseSectionIndex = BaseSections.IndexOfByPredicate([MaterialIndex](const FSkelMeshSection& BaseSection)
							{
								return BaseSection.MaterialIndex == MaterialIndex;
							});
						if (BaseLODInfo->LODMaterialMap.IsValidIndex(BaseSectionIndex))
						{
							LODInfo->LODMaterialMap[SectionIndex] = BaseLODInfo->LODMaterialMap[BaseSectionIndex];
							bHasMaterialOverride |= LODInfo->LODMaterialMap[SectionIndex] != INDEX_NONE;
						}
					}
					if (!bHasMaterialOverride)
					{
						LODInfo->LODMaterialMap.Empty();
					}
				}
				else if (!LODInfo->LODMaterialMap.IsEmpty() && !State.PreviousSections.IsEmpty())
				{
					TArray<int32> NewMaterialMap;
					NewMaterialMap.Init(INDEX_NONE, LODModel.Sections.Num());
					TArray<bool> UsedPreviousSection;
					UsedPreviousSection.Init(false, State.PreviousSections.Num());
					bool bHasMaterialOverride = false;

					for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
					{
						const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
						for (int32 PrevIdx = 0; PrevIdx < State.PreviousSections.Num(); ++PrevIdx)
						{
							if (!UsedPreviousSection[PrevIdx] && State.PreviousSections[PrevIdx].MaterialIndex == Section.MaterialIndex)
							{
								UsedPreviousSection[PrevIdx] = true;
								NewMaterialMap[SectionIndex] = State.PreviousSections[PrevIdx].MaterialMapOverride;
								bHasMaterialOverride |= NewMaterialMap[SectionIndex] != INDEX_NONE;
								break;
							}
						}
					}

					if (bHasMaterialOverride)
					{
						LODInfo->LODMaterialMap = MoveTemp(NewMaterialMap);
					}
					else
					{
						LODInfo->LODMaterialMap.Empty();
					}
				}
				LODInfo->bHasBeenSimplified = true;

#if WITH_EDITORONLY_DATA
				if (bSource && LODIndex == 0)
				{
					if (const UAssetImportData* AssetImportData = SkeletalMesh->GetAssetImportData())
					{
						LODInfo->SourceImportFilename = AssetImportData->GetFirstFilename();
					}
				}
#endif
			}
		}
		else
		{
			UE_LOGF(LogSkeletalMeshBuilder, Error, "%ls: The LOD model could not be built.", *State.MeshPath);
			bSucceeded = false;
		}

		// Re-apply the clothing using the UserSectionsData, this will ensure we remap correctly the cloth if the reduction has change the number of sections
		FLODUtilities::RestoreClothingFromBackup(SkeletalMesh, State.ClothingBindings, LODIndex);
		LODModel.SyncronizeUserSectionsDataArray();
	}

	return bSucceeded;
}

#undef LOCTEXT_NAMESPACE
