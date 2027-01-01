// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Animation/ReferenceSkeletonModifier.h"
#include "CoreMinimal.h"
#include "ReferenceSkeleton.h"

struct FDataflowSkeleton;

/**
 * Shared primitives for the bone-naming plans (hubbed quadruped / winged, biped, radial limb,
 * segmented).
 *
 * Optional behavior is exposed as parameters whose DEFAULTS give the plain variant:
 *
 *   WalkChain       - bAnatomicalBranchStop = false
 *   ComputeBranches - InitThetaDown is always computed; only the legacy angle classification reads it
 *   NonLegTipDegree - MinBranchCount (the hubbed plan passes 0)
 *   EmitSubtree     - bSpikeFilter = false
 *   EmitChainT      - MaxEmit = INT32_MAX
 *
 * EffectiveDegree with SpikeMaxBoneCount == 0 is identical to raw adjacency degree, because
 * SubtreeSize always returns at least 1. That is how a caller asks for plain-degree hub
 * finding (the deprecated QuadrupedBoneNaming node does) from the same implementation.
 */
namespace DataflowSkeletonNodes
{
	namespace BoneNaming
	{
		/** One branch walked outward from a hub bone. */
		struct FBoneChain
		{
			int32         FirstBone     = INDEX_NONE;
			TArray<int32> Bones;
			float         LateralExtent = 0.f;
			/** Degrees between (hub -> chain tip) and world -Z. Read only by the legacy angle classification. */
			float         InitThetaDown = 0.f;
		};

		/**
		 * Cached traversal data for an input skeleton: component-space transforms, bone
		 * positions, directed children, and undirected adjacency.
		 */
		struct FSkeletonGraph
		{
			const TArray<FMeshBoneInfo>* BoneInfo = nullptr;
			const TArray<FTransform>*    RefPose  = nullptr;

			TArray<FTransform>    CompSpace;
			TArray<FVector>       Pos;
			TArray<TArray<int32>> Children;
			TArray<TArray<int32>> Adj;

			int32 Root     = 0;
			int32 NumBones = 0;

			/**
			 * Returns false when the skeleton has fewer than MinBones bones. The hubbed plan
			 * needs two (there is nothing to classify below that); the per-bone plans accept one.
			 */
			bool Build(const FDataflowSkeleton& InSkeleton, int32 MinBones = 2);

			/**
			 * As Build, from a raw FReferenceSkeleton - so a template USkeleton can be measured
			 * with the same primitives as a Dataflow input.
			 */
			bool BuildFromReferenceSkeleton(const FReferenceSkeleton& InRefSkeleton, int32 MinBones = 1);

			const FMeshBoneInfo& Info(int32 Bone) const
			{
				return (*BoneInfo)[Bone];
			}

			FString NameOf(int32 Bone) const
			{
				return (*BoneInfo)[Bone].Name.ToString();
			}
		};

		/** Total bones reachable from Root without crossing back through ExcludeBack. Always >= 1. */
		int32 SubtreeSize(const FSkeletonGraph& Graph, int32 Root, int32 ExcludeBack);

		/** Greatest hop distance from Root without crossing back through ExcludeBack. */
		int32 SubtreeDepth(const FSkeletonGraph& Graph, int32 Root, int32 ExcludeBack);

		/**
		 * Neighbor count ignoring neighbors whose own subtree is <= SpikeMaxBoneCount bones,
		 * so toes, horns and single-bone stubs cannot inflate a bone's degree and steal a hub
		 * slot. Pass 0 for plain adjacency degree.
		 */
		int32 EffectiveDegree(const FSkeletonGraph& Graph, int32 Bone, int32 SpikeMaxBoneCount);

		/** Index of the bone with this exact input name, or INDEX_NONE. Empty name returns INDEX_NONE. */
		int32 FindBoneByName(const FSkeletonGraph& Graph, const FString& BoneName);

		/** Bone count of the DIRECTED subtree rooted at Start (follows Children only). */
		int32 CountDirectedSubtree(const FSkeletonGraph& Graph, int32 Start);

		/** Hop count from Bone up to the skeleton root along ParentIndex. */
		int32 RootDepth(const FSkeletonGraph& Graph, int32 Bone);

		/**
		 * The two highest-effective-degree bones - the pelvis and chest hubs. OutHub1 receives
		 * the highest, OutHub2 the second highest (or a copy of OutHub1 when the skeleton has
		 * only one candidate).
		 */
		void FindTwoHubs(const FSkeletonGraph& Graph, int32 SpikeMaxBoneCount,
			int32& OutHub1, int32& OutHub2,
			int32* OutDeg1 = nullptr, int32* OutDeg2 = nullptr);

		/** Undirected BFS shortest path Hub1 -> Hub2. Falls back to { Hub1, Hub2 } when unreachable. */
		TArray<int32> BfsSpine(const FSkeletonGraph& Graph, int32 Hub1, int32 Hub2);

		/**
		 * Walks a single-child chain outward from Start (arriving from From), continuing past a
		 * branch point only when one subtree is deeper than the runner-up by at least
		 * RequiredGap.
		 *
		 * OutLinearLen, when supplied, receives the bone count collected BEFORE the first
		 * deepest-subtree extension. Callers measure lateral extent over that prefix only.
		 *
		 * RequiredGap 2 is conservative (safe for neck and tail walks - will not absorb ears);
		 * 1 extends past any strict depth winner and is used to re-walk legs after
		 * classification so tip helpers get pruned.
		 *
		 * bAnatomicalBranchStop stops the walk at genuine anatomical branch points (a foot with
		 * 3+ toes, or 2 branches that both have non-trivial subtrees) so the tip's children can
		 * be emitted individually under their input names.
		 */
		TArray<int32> WalkChain(const FSkeletonGraph& Graph, int32 Start, int32 From,
			int32* OutLinearLen = nullptr, int32 RequiredGap = 2,
			bool bAnatomicalBranchStop = false);

		/**
		 * Every branch off Hub that is not part of SpineSet, walked outward and sorted by
		 * descending lateral extent. RawAxis is the unsigned hub-to-hub axis; DownVec is world
		 * -Z and only affects InitThetaDown.
		 */
		TArray<FBoneChain> ComputeBranches(const FSkeletonGraph& Graph, int32 Hub,
			const TSet<int32>& SpineSet, const FVector& RawAxis, const FVector& DownVec);

		/**
		 * Side branches that leave the body at Junction, a bone adjacent to Hub, rather than at Hub
		 * itself. The medial axis can split one 4-way hip or shoulder junction into two 3-way
		 * junctions a bone apart, which roots one limb on the first tail, neck or spine bone.
		 *
		 * Returns nothing unless Junction's EffectiveDegree is >= 3. Every other neighbor of Junction
		 * is a candidate except Hub, Continuation (the next bone along Junction's own chain), spine
		 * bones and spike-sized subtrees. Candidates are walked away from Junction, and their lateral
		 * extent is measured from Hub so they compare with Hub's own branches.
		 */
		TArray<FBoneChain> ComputeSplitHubBranches(const FSkeletonGraph& Graph, int32 Hub,
			int32 Junction, int32 Continuation, const TSet<int32>& SpineSet, int32 SpikeMaxBoneCount,
			const FVector& RawAxis, const FVector& DownVec);

		/**
		 * Off-chain neighbor count at the tip of the LEAST lateral branch - the head-end
		 * signal (jaw, ears, eyes) used to tell chest from pelvis. Returns 0 when there are at
		 * most MinBranchCount branches.
		 */
		int32 NonLegTipDegree(const FSkeletonGraph& Graph, const TArray<FBoneChain>& Branches,
			int32 Hub, int32 MinBranchCount);

		/** Orders the first two branches so the left one (higher LateralVec dot) comes first. */
		void SortLR(const FSkeletonGraph& Graph, TArray<FBoneChain>& Branches,
			const FVector& HubPos, const FVector& LateralVec);

		/** Per-branch measurements used to tell limbs from midline structures. */
		struct FBranchMetrics
		{
			/** Index into the hub's branch array. */
			int32 Branch        = INDEX_NONE;
			/** dot(branch root - hub, LateralVec), normalized by body length. Sign gives the side. */
			float SignedLateral = 0.f;
			/** Chain tip height as a fraction of the skeleton's Z span, 0 = lowest, 1 = highest. */
			float TipHeight     = 0.f;
			int32 ChainLength   = 0;
		};

		/** Lowest and highest bone Z across the whole skeleton. Span is clamped away from zero. */
		void GetSkeletonZRange(const FSkeletonGraph& Graph, float& OutMinZ, float& OutSpan);

		/**
		 * Splits a hub's branches into midline singles (neck, tail, dorsal stubs) and mirrored
		 * limb pairs, which is what lets limb counts be derived rather than entered.
		 *
		 * Creatures are bilaterally symmetric: limbs come in opposite-signed lateral pairs while
		 * the neck and tail sit on the midline at |lateral| ~ 0.
		 *
		 * Pairs are matched BY RANK within each side - each side sorted by |SignedLateral|
		 * descending, then paired index-by-index - NOT by a magnitude tolerance. Real pairs can be
		 * noticeably asymmetric (a measured wing pair is +0.268 / -0.340, a 27% mismatch) and a
		 * tolerance test would reject them.
		 *
		 * Branches that cannot be paired land in OutUnpaired so the caller can report them rather
		 * than promote a lone branch to a limb.
		 */
		void ClassifyHubBranches(const FSkeletonGraph& Graph, const TArray<FBoneChain>& Branches,
			const FVector& HubPos, const FVector& LateralVec,
			float BodyLength, float MinZ, float ZSpan, float MidlineLateralFraction,
			TArray<FBranchMetrics>& OutMidline,
			TArray<TPair<FBranchMetrics, FBranchMetrics>>& OutPairs,
			TArray<FBranchMetrics>& OutUnpaired);

		/**
		 * Given limb pairs sorted ascending by mean tip height, returns the index of the first pair
		 * belonging to the UPPER group - the wings - or INDEX_NONE when there is no split.
		 *
		 * Wings sit far above legs on the same creature, so the largest gap between consecutive
		 * pairs is the boundary. This is deliberately relative: an absolute height or angle cannot
		 * classify both a grounded quadruped and a dragon whose legs are nowhere near the ground.
		 * The gap must exceed MinGap, so two leg pairs are not split into legs plus wings.
		 */
		int32 FindTipHeightSplit(const TArray<TPair<FBranchMetrics, FBranchMetrics>>& SortedPairs,
			float MinGap);

		/** Mean tip height of a pair. */
		inline float PairTipHeight(const TPair<FBranchMetrics, FBranchMetrics>& Pair)
		{
			return (Pair.Key.TipHeight + Pair.Value.TipHeight) * 0.5f;
		}

		/**
		 * Truncates a neck chain at the actual head. Priority: HeadBoneOverride by name, then
		 * the earliest bone with an off-chain neighbor whose Z is within the top 10% of the
		 * chain's Z range, then the highest-Z bone.
		 */
		void TruncateAtHead(const FSkeletonGraph& Graph, FBoneChain& Chain, int32 Hub,
			const FString& HeadBoneOverride);

		/**
		 * World transforms for Chain resampled to OutCount entries.
		 *
		 * When OutCount equals Chain.Num() the input transforms are returned verbatim, which
		 * preserves exact input positions and rotations. Otherwise the chain is arc-length
		 * parameterized and OutCount samples are placed at equal arc fractions, so entry 0
		 * lands on Chain[0] and the last entry on Chain.Last().
		 *
		 * Used for tail chains by the hubbed plan and the biped naming plan.
		 */
		TArray<FTransform> ResampleChainArcLength(const FSkeletonGraph& Graph,
			const TArray<int32>& Chain, int32 OutCount);

		/**
		 * Count transforms interpolated strictly between From and To at even fractions
		 * (location lerped, rotation slerped, scale lerped) - the synthetic spine and neck
		 * bones. Returns empty when Count <= 0.
		 */
		TArray<FTransform> SynthesizeEvenChain(const FTransform& From, const FTransform& To,
			int32 Count);

		/**
		 * Mirrors a left/right transform pair against itself, elementwise over the shorter of
		 * the two arrays: Z averaged, |Y| averaged with each side's original sign preserved,
		 * X untouched.
		 *
		 * The hubbed plan applies it to both the foreleg and the hindleg pair when
		 * bSymmetrizeLegPairs is set.
		 */
		void SymmetrizeTransformPair(TArray<FTransform>& Left, TArray<FTransform>& Right);

		/**
		 * Cumulative arc-length fraction of each bone along Chain: 0 at the first entry, 1 at the
		 * last. Used to read a template chain's joint spacing so a detected chain can be sampled
		 * at the same proportions.
		 */
		void GetChainArcFractions(const FSkeletonGraph& Graph, const TArray<int32>& Chain,
			TArray<float>& OutFractions);

		/**
		 * Samples Chain at the given arc-length fractions (each 0..1), one output transform per
		 * fraction. Endpoints are pinned exactly.
		 *
		 * This is the anatomical counterpart to ResampleChainArcLength: rather than spacing joints
		 * evenly, it places them where the template says they belong. Even spacing puts a leg's
		 * four joints at 0/33/67/100%, which lands the ankle well above where it should be.
		 */
		TArray<FTransform> SampleChainAtFractions(const FSkeletonGraph& Graph,
			const TArray<int32>& Chain, const TArray<float>& Fractions);

		/**
		 * Removes the single most-collinear interior bone from Chain - the one whose incoming
		 * and outgoing segments deviate least - and returns the removed bone index, or
		 * INDEX_NONE when Chain has fewer than 3 entries.
		 *
		 * Used to thin over-long limb chains where a global collinearity threshold is too
		 * coarse. The deflection angle Acos(dot) is minimized; any measure monotonic in dot
		 * (such as 1 - dot) would select the same bone.
		 */
		int32 RemoveMostCollinearInterior(const FSkeletonGraph& Graph, TArray<int32>& Chain);

		/**
		 * Repeatedly removes the most-collinear interior bone until Chain holds at most MaxLen
		 * entries (never dropping below 2). Removed bone indices are appended to OutRemoved
		 * when supplied.
		 */
		void TrimChainToLength(const FSkeletonGraph& Graph, TArray<int32>& Chain, int32 MaxLen,
			TArray<int32>* OutRemoved = nullptr);

		/**
		 * Appends bones to an output skeleton, tracking which input bones have been consumed by
		 * a renamed chain so EmitSubtree only picks up true off-chain children.
		 */
		class FEmitter
		{
		public:
			FEmitter(const FSkeletonGraph& InGraph, FReferenceSkeletonModifier& InModifier)
				: Graph(InGraph)
				, Modifier(InModifier)
			{
			}

			/** Adds one bone at world transform WTM under ParentIdx. Returns its output index. */
			int32 Emit(const FString& BoneName, const FTransform& WTM,
				const FTransform* ParentWTM, int32 ParentIdx);

			/**
			 * Recursively emits the directed children of BoneIdx under their original names,
			 * skipping consumed bones. bSpikeFilter additionally drops children whose directed
			 * subtree is <= SpikeMaxBoneCount bones (dorsal spikes, horns).
			 */
			void EmitSubtree(int32 BoneIdx, int32 ParentOutIdx, const FTransform& ParentWTM,
				bool bSpikeFilter = false, int32 SpikeMaxBoneCount = 0);

			/**
			 * Emits Chain at the bones' own component-space transforms, named from Names with
			 * Prefix. Bones past the end of Names get the last name plus a numeric suffix.
			 * Branches off the chain tip are preserved via EmitSubtree.
			 */
			void EmitChain(const TArray<int32>& Chain, const TArray<FString>& Names,
				const FString& Prefix, int32 ParentIdx, const FTransform& ParentWTM);

			/**
			 * As EmitChain but placing bones at pre-computed world transforms. Emits at most
			 * MaxEmit bones. Returns the last output index and its world transform so callers
			 * can continue a chain.
			 */
			TPair<int32, FTransform> EmitChainT(const TArray<int32>& Chain,
				const TArray<FTransform>& XForms, const TArray<FString>& Names,
				const FString& Prefix, int32 ParentIdx, const FTransform& ParentWTM,
				bool bDoSubtree = true, int32 MaxEmit = INT32_MAX);

			void MarkConsumed(int32 Bone);
			void MarkConsumed(const TArray<int32>& Bones);

			/** True when Bone was already emitted as part of a renamed chain. */
			bool IsConsumed(int32 Bone) const
			{
				return ConsumedInputBones.Contains(Bone);
			}

			/**
			 * True when Bone is consumed, was emitted under its input name by EmitSubtree, or was
			 * dropped there by the spike filter. Any other input bone vanished without a report.
			 */
			bool IsAccounted(int32 Bone) const
			{
				return ConsumedInputBones.Contains(Bone) || SubtreeHandledBones.Contains(Bone);
			}

			int32 Num() const
			{
				return NumAdded;
			}

			/** How many emitted bones had to be renamed to keep their names unique. */
			int32 NumRenamed() const
			{
				return RenameCount;
			}

		private:
			const FSkeletonGraph&       Graph;
			FReferenceSkeletonModifier& Modifier;
			TSet<int32>                 ConsumedInputBones;
			TSet<int32>                 SubtreeHandledBones;
			TSet<FName>                 EmittedNames;
			int32                       NumAdded = 0;
			int32                       RenameCount = 0;
		};
	}
}
