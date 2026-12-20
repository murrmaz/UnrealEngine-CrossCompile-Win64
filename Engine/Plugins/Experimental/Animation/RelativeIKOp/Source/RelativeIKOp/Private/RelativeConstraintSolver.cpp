// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RelativeConstraintSolver.h"

#include "PoseOverlay.h"
#include "RelativeBodyAnimAttributes.h"
#include "RelativeBodyTransform.h"
#include "Rig/IKRigDataTypes.h"
#include "Eigen/Dense"

// TODO: Is it worth the template or should we just go back to int arg
template<int P>
double RationalSmoothStepdown(double Distance, double DistThreshold, double DistHalfPointLambda)
{
	constexpr double kEps = UE_DOUBLE_SMALL_NUMBER;
	
	double x = FMath::Clamp(Distance / DistThreshold, 0., 1.);
	double a = FMath::Clamp(DistHalfPointLambda, kEps, 1.-kEps);
	const double ax = (1.0-a)*x;
	const double iax = a*(1.0-x);
	
	double r1 = ax;
	double r2 = iax;
	
	if constexpr (P > 1) 
	{
		for (int i = 1; i < P; ++i)
		{
			r1 *= ax;
			r2 *= iax;
		}
	}
	return (r2) / (r1 + r2);
}

// TODO: Can probably remove these once all callers run through ComputePairConstraints
template double RationalSmoothStepdown<1>(double, double, double);
template double RationalSmoothStepdown<2>(double, double, double);
template double RationalSmoothStepdown<3>(double, double, double);
template double RationalSmoothStepdown<4>(double, double, double);
template double RationalSmoothStepdown<5>(double, double, double);

// Forward declare matrix build helpers
void BuildBlockDiagonalDeltas(
	Eigen::Ref<Eigen::MatrixXd> OutWeights,
	Eigen::Ref<Eigen::MatrixXd> OutOffsets,
	Eigen::Ref<Eigen::MatrixXd> OutTotalWeights,
	const TArray<FSolverNodeConstraint>& Constraints,
	const FRelativeConstraintsContext& SolverContext,
	const FRelativeConstraintSolverParams& SolveParams);

void BuildCoupledScaling(
	Eigen::Ref<Eigen::MatrixXd> OutWeights,
	Eigen::Ref<Eigen::MatrixXd> OutOffsets,
	const TArray<FSolverNodeConstraint>& Constraints,
	const FRelativeConstraintsContext& SolverContext,
	const FRelativeConstraintSolverParams& SolveParams,
	const TArray<int32>& ScaleTargets);



static bool CalcLineSphereIntersectRange(FDoubleInterval& OutRange, const FVector& Center, double Radius, const FVector& StartPoint, const FVector& EndPoint)
{
	// NOTE: This function assumes two intersection points and returns valid positive ratios along line from start point, false if invalid/no intersection
	// Used for getting the endpoints of feasible range
	FVector LineVec = EndPoint - StartPoint;
	FVector LocPt = StartPoint - Center;

	double a = LineVec.SquaredLength();
	double b = FVector::DotProduct(LineVec, LocPt);
	double c = LocPt.SquaredLength() - Radius*Radius;
	if (LineVec.IsNearlyZero())
	{
		// Line is ill-defined, use midpoint
		OutRange = {0.5,0.5};
		return false;
	}
	
	if (b*b - a*c < 0.0)
	{
		// No intersection, return closest point on line (clamped to line segment outside this function)
		OutRange = {-b/a, -b/a};
		return false;
	}
	
	double B = FMath::Sqrt(b*b - a*c);
	double MaxRange = (-b + B) / a;
	double MinRange = (-b - B) / a;
	OutRange = {MinRange, MaxRange};

	return true;
}

void ComputeNodeFeasibilityRange(FDoubleInterval& OutFeasibleRange, const FPoseOverlay& PoseOverlay, const FVector& TargetOffsetVec, int32 TargetBoneIdx, int32 ChainBoneIdx, double ChainLength, double FeasibilityLengthBias = 0.0)
{
	OutFeasibleRange = {0.0, 1.0};
	
	if (ChainBoneIdx == INDEX_NONE || !PoseOverlay.GetBasePose().IsValidIndex(TargetBoneIdx))
	{
		return;
	}
	
	FVector BoneLoc = PoseOverlay[TargetBoneIdx].GetLocation();
	FVector ChainRootLoc = PoseOverlay[ChainBoneIdx].GetLocation();
	
	double CheckRadius = FMath::Max(ChainLength + FeasibilityLengthBias, 0.0);

	FVector StartBoneLoc = BoneLoc;
	FVector EndBoneLoc = BoneLoc + TargetOffsetVec;
			
	double ChainDistStart = FVector::Distance(StartBoneLoc, ChainRootLoc);
	double ChainDistEnd = FVector::Distance(EndBoneLoc, ChainRootLoc);

	FDoubleInterval IntersectRange;
	if (FMath::Max(ChainDistStart, ChainDistEnd) <= CheckRadius)
	{
		// Whole range is feasible
		OutFeasibleRange = {0.0,1.0};
		return;
	}

	// If valid intersect: Sphere intersection range (return clamped to line segment) 
	// No valid intersect: Closest point to sphere (return clamped to line segment)
	CalcLineSphereIntersectRange(IntersectRange, ChainRootLoc, CheckRadius, StartBoneLoc, EndBoneLoc);
	OutFeasibleRange = {FMath::Clamp(IntersectRange.Min, 0.0,1.0), FMath::Clamp(IntersectRange.Max, 0.0,1.0)};
}


double GetDistanceWeight(EDistanceWeightMode DistanceWeightMode, double Distance, double DistThreshold, double DistHalfPointLambda)
{
	switch (DistanceWeightMode)
	{
	case EDistanceWeightMode::Linear:
		return RationalSmoothStepdown<1>(Distance, DistThreshold, DistHalfPointLambda);
	case EDistanceWeightMode::Quadratic:
		return RationalSmoothStepdown<2>(Distance, DistThreshold, DistHalfPointLambda);
	case EDistanceWeightMode::Cubic:
		return RationalSmoothStepdown<3>(Distance, DistThreshold, DistHalfPointLambda);
	case EDistanceWeightMode::Quartic:
		return RationalSmoothStepdown<4>(Distance, DistThreshold, DistHalfPointLambda);
	}
	
	if (Distance > DistThreshold)
	{
		return 0.0;
	}
	
	return 1.0;
}


FTransform BuildFloorTransform(const FQuat& Rotation, const FVector& Translation, double SourceScale)
{
	return FTransform(Rotation, Translation * SourceScale);
}

bool VerifyFloorConstraint(const FQuat& FloorOrient)
{
	// TODO: Probably should do real angle math, but angle causing > 5x seems a reasonable cutoff
	const double MinFloorProjection = 0.2;
	const FVector FloorNormal = FloorOrient.RotateVector(FVector::UpVector);
	const double GravityProj = FVector::DotProduct(FloorNormal, FVector::UpVector);
	return (GravityProj >= MinFloorProjection);
}

void ComputePairConstraints(
	TArray<FSolverNodeConstraint>& OutConstraints,
	TArray<FNodeFloorResult>& OutNodeFloorResults,
	const FRelativeConstraintsContext& SolverContext,
	const FRelativeConstraintComputeParams& ConstraintParams,
	double SourceScale)
{
	const double InvSourceScale = (ConstraintParams.bIgnoreSourceScale) ? 1.0 / SourceScale : 1.0;
	
	// These are convenience settings so just have it available everywhere
	const FVector UpDir = FVector::UpVector;
	// Dynamic floor passed as part of constraint params
	const FQuat FloorOrient = ConstraintParams.FloorOrientation;
	const FVector FloorOffset = ConstraintParams.FloorOffset;
	
	// Per-edge (baked/runtime) decide on source tfm, target always uses dynamic floor
	const FTransform SourceFloorTfm = BuildFloorTransform(FloorOrient, FloorOffset, SourceScale);
	const FTransform TargetFloorTfm = BuildFloorTransform(FloorOrient, FloorOffset);
	
	// Convenience accessors
	const TArray<FRelativeBodyPairData>& Edges = SolverContext.GraphData.Edges;
	const TArray<FRelativeBodyEdgeNodeData>& EdgeNodes = SolverContext.GraphData.EdgeNodes;
	
	const TArray<FTransform>& SourcePose = SolverContext.SourcePose;
	const FPoseOverlay& TargetPoseOverlay = SolverContext.TargetPose;
	
	const FRelativeNodeTargetContainer& TargetContainer = SolverContext.TargetContainer;
	OutConstraints.Init({}, 2*TargetContainer.NumActiveEdges());
	OutNodeFloorResults.Init({}, SolverContext.NodeData.Num());
	
	static const FName FloorName("Floor");
	for (int32 ActiveEdgeIdx : TargetContainer.GetActiveEdges())
	{
		const int32 EdgeIdx = TargetContainer.GetEdgeIdx(ActiveEdgeIdx);
		
		const int32 NodeIdxA = EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 NodeIdxB = EdgeNodes[2*EdgeIdx+1].NodeIndex;
		
		// // TODO: Potentially could use these for node-weighting terms in baked data?
		// // Early outs for user-edited weight terms (runtime graph)
		// const double NodeWeightA = SolverContext.NodeData[NodeIdxA].Weight;
		// const double NodeWeightB = SolverContext.NodeData[NodeIdxB].Weight;
		// const double EdgeWeight = (SolverContext.EdgeData.Num() > 0) ? SolverContext.EdgeData[EdgeIdx].Weight : 1.0;
		// if (FMath::IsNearlyZero(NodeWeightA) || FMath::IsNearlyZero(NodeWeightB) || FMath::IsNearlyZero(EdgeWeight))
		// {
		// 	continue;
		// }
		
		// Static graph node data ref
		const FRelativeBodyNodeData& NodeGraphDataA = SolverContext.GraphData.Nodes[NodeIdxA];
		const FRelativeBodyNodeData& NodeGraphDataB = SolverContext.GraphData.Nodes[NodeIdxB];
		
		// Computed (or static) source->target node data
		const FNodeTargetFrameData& NodeDataA = SolverContext.NodeData[NodeIdxA];
		const FNodeTargetFrameData& NodeDataB = SolverContext.NodeData[NodeIdxB];
		
		// Node delta data (history, velocities, etc.)
		const FNodeTargetDeltaData& DeltaDataA = SolverContext.DeltaData[NodeIdxA];
		const FNodeTargetDeltaData& DeltaDataB = SolverContext.DeltaData[NodeIdxB];
		
		const double AttachScaleA = NodeDataA.BaseAttachScale + DeltaDataA.AccumDeltaScale;
		const double AttachScaleB = NodeDataB.BaseAttachScale + DeltaDataB.AccumDeltaScale;
		
		bool bIsFloorConstraint = (NodeGraphDataB.BoneName == FloorName);
		
		// TODO: Allow selecting a subset of body pairs in retargeter
		
		int32 SourceBoneIdxA = NodeDataA.SourceSkelIndex; 
		int32 SourceBoneIdxB = NodeDataB.SourceSkelIndex;
		
		if (SourceBoneIdxA == INDEX_NONE || SourceBoneIdxB == INDEX_NONE)
		{
			continue;
		}
		
		// TODO: Currently assume all "invalid" bone indices imply floor constraint
		bool bBakedEdge = SolverContext.EdgeData[EdgeIdx].bIsBaked;
		bool bRuntimeFloor = bIsFloorConstraint && !bBakedEdge;
		const FTransform SourceComputedTfm = (bRuntimeFloor) ? SourceFloorTfm : FTransform::Identity;
		
		// Get valid transforms for bones (can have "global" bone => identity transform)
		const FTransform SourceBoneTfmA = SourcePose.IsValidIndex(SourceBoneIdxA) ? SourcePose[SourceBoneIdxA] : FTransform::Identity;
		const FTransform SourceBoneTfmB = SourcePose.IsValidIndex(SourceBoneIdxB) ? SourcePose[SourceBoneIdxB] : SourceComputedTfm;
		
		int32 TargetBoneIdxA = NodeDataA.TargetSkelIndex;
		int32 TargetBoneIdxB = NodeDataB.TargetSkelIndex;
		
		if (TargetBoneIdxA == INDEX_NONE || TargetBoneIdxB == INDEX_NONE)
		{
			continue;
		}
		
		// Allow amplify for non-fixed attach<->target pairs
		bool bAmplifyPair = (!Edges[EdgeIdx].bNeverAmplify) && ((NodeGraphDataA.bAttachBone && !NodeDataB.bIsFixed) || (NodeGraphDataB.bAttachBone && !NodeDataA.bIsFixed));
        		
		// TODO: Properly handle constraint types here
		ERelativeBodyNodeConstraintType ConstraintType = SolverContext.EdgeData[EdgeIdx].ConstraintType;
		// Floor constraints should always end up being FVector::UpVector in "bone" space
		const FVector PlaneNormalB = FVector(Edges[EdgeIdx].PlaneNormal);
		
		const TArray<FTransform>& TargetPose = TargetPoseOverlay.GetBasePose();
		const FTransform TargetBoneTfmA = TargetPose.IsValidIndex(TargetBoneIdxA) ? TargetPoseOverlay[TargetBoneIdxA] : FTransform::Identity;
		const FTransform TargetBoneTfmB = TargetPose.IsValidIndex(TargetBoneIdxB) ? TargetPoseOverlay[TargetBoneIdxB] : TargetFloorTfm;
		
		// Compute source transforms and source-space vertex distance
		const FVector3f& NodeLocalPosA = SolverContext.BodyData.LocalPairPts[2*ActiveEdgeIdx+0];
		const FVector3f& NodeLocalPosB = SolverContext.BodyData.LocalPairPts[2*ActiveEdgeIdx+1];
		
		FVector SourceVertA(NodeLocalPosA);
		FVector SourceVertB(NodeLocalPosB);

		FRelativeBodyTransform SourceTfmA;
		FRelativeBodyTransform SourceTfmB;
		// Per-node source bone scale is only applied to body transforms (InvSourceScale/thresholds stay on the global SourceScale)
		const double SourceBodyScaleA = SourceScale * NodeDataA.SourceBoneScale;
		const double SourceBodyScaleB = SourceScale * NodeDataB.SourceBoneScale;
		ComputeBodyTransform(SourceTfmA, NodeDataA.SourceOffsetTfm, SourceBoneTfmA, FQuat::Identity, SourceBodyScaleA);
		ComputeBodyTransform(SourceTfmB, NodeDataB.SourceOffsetTfm, SourceBoneTfmB, FQuat::Identity, SourceBodyScaleB);

		FVector SourceVertCompPosA = ApplyBodyTransform(SourceTfmA, SourceVertA);
		FVector SourceVertCompPosB = ApplyBodyTransform(SourceTfmB, SourceVertB);

		// Compute Source pair verts as represented in alternate pair body local space: (A in B: A_B) or (B in A: B_A)
		FVector SourceVertA_B = InverseBodyTransform(SourceTfmB, SourceVertCompPosA);
		FVector SourceVertB_A = InverseBodyTransform(SourceTfmA, SourceVertCompPosB);
	
		//---------------------------------
		// Get verts retargeted using physics body oriented scale

		FRelativeBodyTransform TargetTfmA;
		FRelativeBodyTransform TargetTfmB;
		ComputeBodyTransform(TargetTfmA, NodeDataA.TargetOffsetTfm, TargetBoneTfmA, NodeDataA.TargetDeltaRot);
		ComputeBodyTransform(TargetTfmB, NodeDataB.TargetOffsetTfm, TargetBoneTfmB, NodeDataB.TargetDeltaRot);

		// Compute A body vert represented in component space relative to A (_A) and B (_B) bodies
		FVector TargetVertPosA_A = ApplyBodyTransform(TargetTfmA, SourceVertA);
		FVector TargetVertPosA_B = ApplyBodyTransform(TargetTfmB, SourceVertA_B);

		// Compute B body vert represented in component space relative to A (_A) and B (_B) bodies
		FVector TargetVertPosB_B = ApplyBodyTransform(TargetTfmB, SourceVertB);
		FVector TargetVertPosB_A = ApplyBodyTransform(TargetTfmA, SourceVertB_A);
	
		// These are the target midpoint positions used for spring constraints in PhysicalIK
		const double RetargetSpringAlpha = ConstraintParams.RetargetSpringAlpha;
		FVector TargetSpringVert_A = FMath::Lerp(TargetVertPosA_A,TargetVertPosB_A, RetargetSpringAlpha);
		FVector TargetSpringVert_B = FMath::Lerp(TargetVertPosA_B, TargetVertPosB_B, RetargetSpringAlpha);
		
		FVector TargetBonePos_A = TargetBoneTfmA.GetLocation();
		FVector TargetBonePos_B = TargetBoneTfmB.GetLocation();
		
		// Rescale for distance checks if "Ignore sources scale" is on
		FVector SourceDistVec = SourceVertCompPosB - SourceVertCompPosA;
		FVector TargetDistVec = TargetVertPosB_B - TargetVertPosA_A;
		// NOTE: We leave SourceVertDist unscaled (+/- "vector") so we can use it for target offset later
		// TODO: More general solution is to compute local-space project (maybe complicated for InPlane case)
		
		double SourceVertDist = -1.0;
		// Special handling for floor constraints runs through the plane-normal path regardless of constraint type
		const bool bCalcAsFullConstraint = (ConstraintType == ERelativeBodyNodeConstraintType::Full && !bIsFloorConstraint);
		if (bCalcAsFullConstraint)
		{
			SourceVertDist = SourceDistVec.Length() + SolverContext.EdgeData[EdgeIdx].SourceDistanceOffset;
		}
		else
		{
			FVector SourceCompNormB = ApplyBodyTransformNormal(SourceTfmB, PlaneNormalB);
			double SourceNormDist = FVector::DotProduct(SourceDistVec, -SourceCompNormB);
			
			// Get plane-normal dist for floor constraint regardless of its type
			// Scale floor constraints up by ground/gravity projection
			const double GravityProj = FVector::DotProduct(SourceCompNormB, UpDir);
			// TODO: consider using SourceDistanceOffset here as well as in full cases?
			SourceVertDist = (bIsFloorConstraint) ? (SourceNormDist / GravityProj) : SourceNormDist;
			
			// TODO: Possibly add inplane constraints (besides planting) at some point
		}
		
		// TODO: Decide if -dist (planar projections) should be left alone since technically they are a weight issue
		double ScaledSourceVertDist =  InvSourceScale * FMath::Abs(SourceVertDist);
		double LinearWeight = FMath::Clamp(1.0 - (ScaledSourceVertDist / ConstraintParams.DistanceThreshold), 0.0, 1.0);
		double SourceWeight = GetDistanceWeight(ConstraintParams.DistanceMode, ScaledSourceVertDist, ConstraintParams.DistanceThreshold, ConstraintParams.DistHalfPointLambda);
		
		double Weight = SourceWeight;
		FVector WeightMultiplier = FVector::OneVector;
		// Offset vector (A -> B) solver tries to get this offset -> 0
		FVector TargetOffsetVec = FVector::ZeroVector;
		FVector TargetRadialA = FVector::ZeroVector;
		FVector TargetRadialB = FVector::ZeroVector;
		if (bCalcAsFullConstraint)
		{
			TargetOffsetVec = TargetSpringVert_B - TargetSpringVert_A;
			TargetRadialA = TargetSpringVert_A - TargetBonePos_A;
			TargetRadialB = TargetSpringVert_B - TargetBonePos_B;
		}
		else
		{
			FVector TargetCompNormB = ApplyBodyTransformNormal(TargetTfmB, PlaneNormalB);
			double TargetNormDist = FVector::DotProduct(TargetDistVec, -TargetCompNormB);
			double TargetOffsetDist = (SourceVertDist - TargetNormDist);
			TargetOffsetVec = TargetOffsetDist * TargetCompNormB;
			
			// This is a bit of a cheat, but we know the actual floor constraint will be pointed up
			const FVector RadialDir = (bIsFloorConstraint) ? UpDir : TargetCompNormB;
			
			FVector FullRadialA = TargetVertPosA_A - TargetBonePos_A;
			FVector FullRadialB = TargetVertPosB_B - TargetBonePos_B;
			TargetRadialA = FullRadialA.ProjectOnToNormal(RadialDir);
			TargetRadialB = FullRadialB.ProjectOnToNormal(RadialDir);
			
			// TODO: Need to actually form orthonormal basis (probably at bake-time) and properly compute weighting diagonal
			// For now can just use comp-sqr because we are only using global plane constraints (e.g. [0,0,1])
			WeightMultiplier = RadialDir * RadialDir;
			if (bIsFloorConstraint)
			{
				// Compute floor threshold from actual threshold * scaled half-point lambda
				// TODO: Consider implications of this heuristic
				const double ActualFloorThreshold = ConstraintParams.DistHalfPointLambda * ConstraintParams.FloorThreshold;
				
				// Use FloorThreshold Instead
				const double SourceFloorDist = InvSourceScale * SourceVertDist;
				SourceWeight = GetDistanceWeight(ConstraintParams.DistanceMode, SourceFloorDist, ConstraintParams.FloorThreshold, ConstraintParams.DistHalfPointLambda);
				
				TargetOffsetVec = FVector::ZeroVector;
				// Apply horizontal floor planting prediction
				if (ConstraintType == ERelativeBodyNodeConstraintType::Full)
				{
					const FVector& SourcePrevLoc = SolverContext.DeltaData[NodeIdxA].PrevSourceLocation;
					const FVector& TargetPrevLoc = SolverContext.DeltaData[NodeIdxA].PrevTargetLocation;
					
					// Apply invsourcescale as part of predictor
					// TODO: May want to apply (if exists) target/source effector chain ratio here, as well
					const FVector SourceDelta = InvSourceScale * (SourceBoneTfmA.GetLocation() - SourcePrevLoc);
					const FVector TargetPredPos = SourceDelta + TargetPrevLoc;
					
					const FVector& AnchorPos = SolverContext.DeltaData[NodeIdxA].AnchorLocation;
					const FVector AnchorPredPos = SourceDelta + AnchorPos;
					
					const FVector TargetPredOffset = FVector::VectorPlaneProject(TargetPredPos - TargetBoneTfmA.GetLocation(), UpDir);
					const FVector AnchorPredOffset = FVector::VectorPlaneProject(AnchorPredPos - TargetBoneTfmA.GetLocation(), UpDir);
					
					const FVector TargetPlantOffset = ConstraintParams.FloorPlantingDeltaRate * TargetPredOffset;
					const FVector AnchorPlantOffset = ConstraintParams.FloorPlantingDeltaRate * AnchorPredOffset;
					
					// Have to fixup dist vec to include the horz offset to get the right drop-height
					const FVector TargetPlantDistVec = TargetDistVec - TargetPlantOffset;
					const FVector AnchorPlantDistVec = TargetDistVec - AnchorPlantOffset;
					
					// Compute distance to plane projection then scale up by gravity projection
					const double GravityProj = FVector::DotProduct(TargetCompNormB, UpDir);
					const double TargetPlantNormDist = FVector::DotProduct(TargetPlantDistVec, -TargetCompNormB) / GravityProj;
					const double AnchorPlantNormDist = FVector::DotProduct(AnchorPlantDistVec, -TargetCompNormB) / GravityProj;
					
					// Guess distance by using weight lower-bound (SourceWeight) on line from target-pred -> anchor-pred
					const double PredDist = FMath::Lerp(TargetPlantNormDist, AnchorPlantNormDist, SourceWeight);
					const double TargetWeight = GetDistanceWeight(ConstraintParams.DistanceMode, PredDist, ActualFloorThreshold, ConstraintParams.DistHalfPointLambda);
					const double PlantFloorWeight = FMath::Lerp((1.0 - ConstraintParams.SourcePlantWeightBlend)*TargetWeight, 1.0, SourceWeight);
					
					// TODO: Better display/differential floor weighting
					const FVector PlaneVec = FVector::ForwardVector + FVector::RightVector;
					const FVector WeightPlane = ConstraintParams.FloorPlantingWeightScale * PlaneVec;
					
					// Use 3-D radial for A
					TargetRadialA = FullRadialA;
					// Hacky, but these are all exact cardinal directions so don't actually need to do the inner prods
					WeightMultiplier = WeightPlane + UpDir;
					TargetOffsetVec = FMath::Lerp(TargetPlantOffset, AnchorPlantOffset, PlantFloorWeight);
					
					// Need to update target dist w/ anchored guess
					TargetDistVec = TargetDistVec - TargetOffsetVec;
					
					OutNodeFloorResults[NodeIdxA].PlantWeight = PlantFloorWeight;
				}
				
				// Compute distance to plane projection then scale up by gravity projection
				const double GravityProj = FVector::DotProduct(TargetCompNormB, UpDir);
				const double TargetFloorNormDist = FVector::DotProduct(TargetDistVec, -TargetCompNormB) / GravityProj;
				const double FloorOffsetDist = (SourceVertDist - TargetFloorNormDist);
				
				// Offset vector (A -> Floor(B)) solver tries to get this offset -> 0
				double TargetFloorOffset = FMath::Max(-TargetFloorNormDist, -ActualFloorThreshold);
				// TODO: See above note (should all planar projections be left +/-)?
				// Recompute source projection here (makes sure source weight is large for below-floor points)
				double TargetWeight = GetDistanceWeight(ConstraintParams.DistanceMode, -TargetFloorOffset, ActualFloorThreshold, ConstraintParams.DistHalfPointLambda);
				TargetOffsetVec += FMath::Lerp(FMath::Lerp(FloorOffsetDist, TargetFloorOffset, TargetWeight), FloorOffsetDist, SourceWeight) * UpDir;
				// TargetOffsetVec = FMath::Lerp(FloorOffsetDist, TargetFloorOffset, TargetWeight) * UpDir;
				const double FloorWeight = FMath::Lerp(TargetWeight, 1.0, SourceWeight);
				Weight = ConstraintParams.FloorConstraintAmplifier * FloorWeight;
				
				// Hand the floor constraint on to the prop floor push-out
				OutNodeFloorResults[NodeIdxA].ConstraintWeight = Weight;
				OutNodeFloorResults[NodeIdxA].LocalLowestPoint = NodeLocalPosA;
			}
		}
	
		FDoubleInterval FeasibleRange_A(0.0, 1.0);
		FDoubleInterval FeasibleRange_B(0.0, 1.0);
	
		bool bNoFeasCheckA = NodeGraphDataA.bAttachBone || NodeDataA.bIsFixed;
		bool bNoFeasCheckB = NodeGraphDataB.bAttachBone || NodeDataB.bIsFixed;
	
		// TODO: Rethink feasibility (shape preservation/fixed verts/prop constraints)
		if (!bNoFeasCheckA)
		{
			int32 ChainStartIdxA = NodeDataA.ChainStartBoneIndex;
			double ChainLengthA = NodeDataA.ChainLength;
			ComputeNodeFeasibilityRange(FeasibleRange_A, TargetPoseOverlay, TargetOffsetVec, TargetBoneIdxA, ChainStartIdxA, ChainLengthA, ConstraintParams.FeasibilityLengthBias);
		}
		if (!bNoFeasCheckB)
		{
			int32 ChainStartIdxB = NodeDataB.ChainStartBoneIndex;
			double ChainLengthB = NodeDataB.ChainLength;
			ComputeNodeFeasibilityRange(FeasibleRange_B, TargetPoseOverlay, -TargetOffsetVec, TargetBoneIdxB, ChainStartIdxB, ChainLengthB, ConstraintParams.FeasibilityLengthBias);
		}
	
		// TODO: Compute realistic alphas for feasibility
		double ContactBlendWeight = LinearWeight;
		double FeasibilityWeight_A = FMath::Lerp(FeasibleRange_A.Min, FeasibleRange_A.Max, ContactBlendWeight);
		double FeasibilityWeight_B = FMath::Lerp(FeasibleRange_B.Min, FeasibleRange_B.Max, ContactBlendWeight);
	
		// We don't actually care what fixed vert target offsets get because they only contribute to offset matrix
		// TODO: Get rid of this and use alpha in weight matrix instead of offset 
		// double MeanFeasibilityWeight = 0.5*(FeasibilityWeight_A+FeasibilityWeight_B);
		double FixedTargetWeight_A = (NodeDataB.bIsFixed) ? FeasibilityWeight_A : 1.0;
		double FixedTargetWeight_B = (NodeDataA.bIsFixed) ? FeasibilityWeight_B : 1.0;
	
		FVector WeightedOffset_A = FixedTargetWeight_A * TargetOffsetVec;
		FVector WeightedOffset_B = -FixedTargetWeight_B * TargetOffsetVec;
	
		// FVector WeightedTargetOffset_O = TargetOffsetVec * (Settings.bMultiBoneSolve? 0.5*(FeasibilityWeight_O+FeasibilityWeight_P): FeasibilityWeight_O);
		// FVector WeightedTargetOffset_P = -TargetOffsetVec * (Settings.bMultiBoneSolve? 0.5*(FeasibilityWeight_O+FeasibilityWeight_P): FeasibilityWeight_P);
		
		OutConstraints[2*ActiveEdgeIdx+0].Radial = TargetRadialA / AttachScaleA;
		OutConstraints[2*ActiveEdgeIdx+1].Radial = TargetRadialB / AttachScaleB;
	
		OutConstraints[2*ActiveEdgeIdx+0].Offset = WeightedOffset_A;
		OutConstraints[2*ActiveEdgeIdx+1].Offset = WeightedOffset_B;
	
		// TODO: Use feasibility weight (ratio?) as alpha in multi-bone solve
		OutConstraints[2*ActiveEdgeIdx+0].Feasibility = FeasibilityWeight_A;
		OutConstraints[2*ActiveEdgeIdx+1].Feasibility = FeasibilityWeight_B;
	
		OutConstraints[2*ActiveEdgeIdx+0].Weight = Weight;
		OutConstraints[2*ActiveEdgeIdx+1].Weight = Weight;
		
		OutConstraints[2*ActiveEdgeIdx+0].WeightVec = WeightMultiplier;
		OutConstraints[2*ActiveEdgeIdx+1].WeightVec = WeightMultiplier;
	
		OutConstraints[2*ActiveEdgeIdx+0].SourceDist = ScaledSourceVertDist;
		OutConstraints[2*ActiveEdgeIdx+1].SourceDist = ScaledSourceVertDist;
		
		OutConstraints[2*ActiveEdgeIdx+0].bAmplifyCloseWeight = bAmplifyPair;
		OutConstraints[2*ActiveEdgeIdx+1].bAmplifyCloseWeight = bAmplifyPair;
	
#if WITH_EDITOR
		// Debug draw verts
		if (ConstraintParams.bWriteDebugData)
		{
			bool bNormalConstraint = ConstraintType == ERelativeBodyNodeConstraintType::Normal;
			
			// Compute bone-local source verts
			FVector DbgSourceA_A = SourceBoneTfmA.InverseTransformPosition(SourceVertCompPosA);
			FVector DbgSourceB_B = SourceBoneTfmB.InverseTransformPosition(SourceVertCompPosB);
			// Compute bone-local target verts (this is so we can show relative to original/solved positions)
			FVector DbgTargetA_A = TargetBoneTfmA.InverseTransformPosition(TargetVertPosA_A);
			FVector DbgTargetB_B = TargetBoneTfmB.InverseTransformPosition(TargetVertPosB_B);
			
			const FVector DbgTargetB_A = TargetBoneTfmA.InverseTransformPosition(TargetVertPosB_A);
			const FVector DbgTargetA_B = TargetBoneTfmB.InverseTransformPosition(TargetVertPosA_B);
			
			if (bNormalConstraint)
			{
				const FVector SourceCompNormBDbg = ApplyBodyTransformNormal(SourceTfmB, PlaneNormalB);
				const FVector TargetCompNormBDbg = ApplyBodyTransformNormal(TargetTfmB, PlaneNormalB);
				
				const double SourceNormDistB = FVector::DotProduct(SourceDistVec, -SourceCompNormBDbg);
				const double TargetNormDistB = FVector::DotProduct(TargetDistVec, -TargetCompNormBDbg);
				
				FVector ApplySourceDir = -SourceCompNormBDbg;
				FVector ApplyTargetDir = -TargetCompNormBDbg;
				
				double ApplySourceDist = SourceNormDistB;
				double ApplyTargetDist = TargetNormDistB;
				
				if (bIsFloorConstraint)
				{
					const double GravitySourceProj = FVector::DotProduct(SourceCompNormBDbg, UpDir);
					const double GravityTargetProj = FVector::DotProduct(TargetCompNormBDbg, UpDir);
					
					ApplySourceDir = -UpDir;
					ApplyTargetDir = -UpDir;
					
					ApplySourceDist = SourceNormDistB / GravitySourceProj;
					ApplyTargetDist = TargetNormDistB / GravityTargetProj;
				}
				
				const FVector DbgSourceProjB_B = SourceVertCompPosA + ApplySourceDir * ApplySourceDist;
				const FVector DbgTargetProjB_B = TargetVertPosA_A + ApplyTargetDir * ApplyTargetDist;

				DbgSourceB_B = SourceBoneTfmB.InverseTransformPosition(DbgSourceProjB_B);
				DbgTargetB_B = TargetBoneTfmB.InverseTransformPosition(DbgTargetProjB_B);
			}
			
			// TODO: Should we just use full weight including amplification and/or final blend weight) for debug?
			OutConstraints[2*ActiveEdgeIdx+0].DbgBaseWeight = Weight;
			OutConstraints[2*ActiveEdgeIdx+1].DbgBaseWeight = Weight;
			
			// The labeling here is kinda confusing but Dbg*A is node relative itself and Dbg*B is relative to the other edge-node
			// Source verts in bone-local space
			OutConstraints[2*ActiveEdgeIdx+0].DbgSourcePosA_A = DbgSourceA_A;
			OutConstraints[2*ActiveEdgeIdx+1].DbgSourcePosA_A = DbgSourceB_B;
			// Target verts in bone-local space
			OutConstraints[2*ActiveEdgeIdx+0].DbgTargetPosA_A = DbgTargetA_A;
			OutConstraints[2*ActiveEdgeIdx+1].DbgTargetPosA_A = DbgTargetB_B;
			
			// Don't bother w/ full parallelogram for planar constraints
			if (!bNormalConstraint)
			{
				// "Other" target verts in bone-local space
				OutConstraints[2*ActiveEdgeIdx+0].DbgTargetPosB_A = DbgTargetB_A;
				OutConstraints[2*ActiveEdgeIdx+1].DbgTargetPosB_A = DbgTargetA_B;
			}
			
			// Full-range offset vector (pre-feasibility-weighting) for constraint space visualization
			OutConstraints[2*ActiveEdgeIdx+0].DbgOffsetVec = TargetOffsetVec;
			OutConstraints[2*ActiveEdgeIdx+1].DbgOffsetVec = -TargetOffsetVec;
			// Clamped alpha point for feasibility
			OutConstraints[2*ActiveEdgeIdx+0].DbgFeasibilityAlpha = FeasibilityWeight_A;
			OutConstraints[2*ActiveEdgeIdx+1].DbgFeasibilityAlpha = FeasibilityWeight_B;
			// Total "valid" feasible range
			OutConstraints[2*ActiveEdgeIdx+0].DbgFeasibleRange = FeasibleRange_A;
			OutConstraints[2*ActiveEdgeIdx+1].DbgFeasibleRange = FeasibleRange_B;
		}
#endif //WITH_EDITOR
	}
}


void AmplifyConstraintWeights(TArray<FSolverNodeConstraint>& UpdateConstraints, const FRelativeConstraintsContext& SolverContext, const FRelativeConstraintAmplifyParams& AmplifyParams)
{
	TArray<int32> AmplifyTargetIdx;
	double MaxEffectWeight = 0.0;
	
	if (FMath::IsNearlyZero(AmplifyParams.BlendAlpha))
	{
		return;
	}
	
	const FRelativeNodeTargetContainer& TargetContainer = SolverContext.TargetContainer;
	int32 NumTargets = TargetContainer.NumTargets();
	AmplifyTargetIdx.Reset(NumTargets);
	for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
	{
		TArrayView<const int32> EffectIndices = TargetContainer.GetEffectActiveEdgeNodes(TargetIdx);
		if (EffectIndices.IsEmpty())
		{
			continue;
		}
				
		bool bAmplifyBone = false;
		double TotalWeight = 0.0;
		for (int Index : EffectIndices)
		{
			const FSolverNodeConstraint& BoneConstraint = UpdateConstraints[Index];
			if (FMath::IsNearlyZero(BoneConstraint.Weight))
			{
				continue;
			}
			
			if (BoneConstraint.bAmplifyCloseWeight && BoneConstraint.SourceDist <= AmplifyParams.AmplifyCloseThreshold)
			{
				bAmplifyBone = true;
				continue;
			}
			
			double TargetWeight = BoneConstraint.Weight;
			TotalWeight += TargetWeight;
		}
		
		if (bAmplifyBone)
		{
			AmplifyTargetIdx.Add(TargetIdx);
		}
		
		// TODO: Is applying max across all amplify weights reasonable?
		MaxEffectWeight = FMath::Max(MaxEffectWeight, TotalWeight);
	}
	
	const double AmpWeight = MaxEffectWeight * AmplifyParams.AmplifyScale;
	for (int32 TargetIdx : AmplifyTargetIdx)
	{
		TArrayView<const int32> EffectIndices = TargetContainer.GetEffectActiveEdgeNodes(TargetIdx);
		for (int Index : EffectIndices)
		{
			FSolverNodeConstraint& BoneConstraint = UpdateConstraints[Index];
			if (!BoneConstraint.bAmplifyCloseWeight || BoneConstraint.SourceDist > AmplifyParams.AmplifyCloseThreshold)
			{
				continue;
			}
			
			const double Weight = BoneConstraint.Weight;
			if (Weight >= AmpWeight)
			{
				continue;
			}
			
			double BlendAlpha = FMath::Clamp((AmplifyParams.AmplifyCloseThreshold - BoneConstraint.SourceDist) / (AmplifyParams.AmplifyCloseThreshold - AmplifyParams.AmplifyCloseDistance), 0.0, 1.0);
			double BlendWeight = FMath::Lerp(BoneConstraint.Weight, AmpWeight, BlendAlpha * AmplifyParams.BlendAlpha);
			
			BoneConstraint.Weight = BlendWeight;
		}
	}
}


void SolveConstraints(
	  TArray<FRelativeConstraintSolveResult>& SolveDeltas,
	  const TArray<FSolverNodeConstraint>& Constraints,
	  const FRelativeConstraintsContext& SolverContext,
	  const TArray<FVector>& Velocity,
	  const FRelativeConstraintSolverParams& SolveParams,
	  bool bSolveAttachScale,
	  bool bApplyDamping)
{
	const FRelativeNodeTargetContainer& TargetContainer = SolverContext.TargetContainer;
	int32 NumTargets = TargetContainer.NumTargets();
	
	// Setup size of SolveDeltas
	SolveDeltas.SetNumUninitialized(NumTargets);
	for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
	{
		SolveDeltas[TargetIdx].PositionDelta = FVector::ZeroVector;
		SolveDeltas[TargetIdx].BlendWeight = FVector::ZeroVector;
		SolveDeltas[TargetIdx].ScaleDelta = 0.0;
	}
	
	// Get targets/nodes that solve for scale as well
	TArray<int32> ScaleTargets;
	ScaleTargets.Reserve(NumTargets);
	if (bSolveAttachScale)
	{
		for (int32 TargetIdx = 0; TargetIdx < TargetContainer.NumTargets(); ++TargetIdx)
		{
			const int32 NodeIdx = TargetContainer.GetNodeIndex(TargetIdx);
			if (SolverContext.GraphData.Nodes[NodeIdx].bAllowScale)
			{
				ScaleTargets.Add(TargetIdx);
			}
		}
	}
	
	int32 NumScales = ScaleTargets.Num();
	
	// Setup matrix sizes
	Eigen::MatrixXd Weights = Eigen::MatrixXd::Zero(3*NumTargets+NumScales, 3*NumTargets+NumScales);
	// Offset cols: Coupled, Anchor, AccumRegularization (can add more here if needed)
	Eigen::MatrixXd Offsets = Eigen::MatrixXd::Zero(3*NumTargets+NumScales, 3);
	
	// Store diagonal weights (coupled/anchored) totals since damping clears info
	Eigen::MatrixXd TargetWeights = Eigen::MatrixXd::Zero(Offsets.rows(), 2);
	BuildBlockDiagonalDeltas(Weights, Offsets.rightCols<2>(), TargetWeights, Constraints, SolverContext, SolveParams);
	if (NumScales > 0)
	{
		BuildCoupledScaling(Weights, Offsets.rightCols<2>(), Constraints, SolverContext, SolveParams, ScaleTargets);
	}
	
	// Update regularization offset col w/ damping/scale accumulator term
	const int32 BiasOffsetCol = 0;
	if (bApplyDamping)
	{
		// Small Offset towards 0 (against total delta) if damping
		for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
		{
			int32 NodeIdx = TargetContainer.GetNodeIndex(TargetIdx);
			if (!SolverContext.NodeData[NodeIdx].bIsDamped)
			{
				continue;
			}

			const FNodeTargetDeltaData& NodeDeltaData = SolverContext.DeltaData[NodeIdx];
			for (int32 Dim = 0; Dim < 3; ++Dim)
			{
				int32 OffsetIdx = NumTargets * Dim;
				Offsets(TargetIdx+OffsetIdx, BiasOffsetCol) = -SolveParams.AttachRegularization * NodeDeltaData.AccumDeltaPos[Dim];
			}
		}
	}
	
	if (NumScales > 0)
	{
		// Small Offset towards 0 (against total delta) for scale components
		const int32 ScaleOffsetIdx = 3*NumTargets;
		for (int32 ScaleIdx = 0; ScaleIdx < NumScales; ++ScaleIdx)
		{
			const int32 ScaleTargetIdx = ScaleTargets[ScaleIdx];
			const int32 NodeIdx = TargetContainer.GetNodeIndex(ScaleTargetIdx);

			const FNodeTargetDeltaData& NodeDeltaData = SolverContext.DeltaData[NodeIdx];
			Offsets(ScaleOffsetIdx + ScaleIdx, BiasOffsetCol) = -SolveParams.AttachScaleRegularization * NodeDeltaData.AccumDeltaScale;
		}
	}
	
	// Solve full (possibly coupled matrix)
	Eigen::MatrixXd Deltas(Offsets.rows(), Offsets.cols());
	Eigen::LLT<Eigen::MatrixXd> MatrixSolver = Weights.selfadjointView<Eigen::Lower>().llt();
	Deltas = MatrixSolver.solve(Offsets);
	bool bNeedSolveAgain = false;
	
	// Helper lambdas for computing "final" delta contribution on a row
	auto ComputeFinalRowDelta = [&Deltas, &TargetWeights](const int32 RowIdx)
		{
			const double wsum = TargetWeights.row(RowIdx).sum();
			const double M = (!FMath::IsNearlyZero(wsum)) ? 1.0 / wsum : 0.0;
			
			const double CoupledDelta = M * TargetWeights(RowIdx,0) * Deltas(RowIdx,1);
			const double AnchorDelta = M * TargetWeights(RowIdx,1) * Deltas(RowIdx,2);
			const double BiasDelta = Deltas(RowIdx, 0);
			
			return CoupledDelta + AnchorDelta + BiasDelta;
		};
	
	auto ComputeFinalScaleDelta = [&Deltas, &TargetWeights, &ScaleTargets, NumTargets](const int32 ScaleIdx)
		{
			const int32 RowIdx = ScaleIdx + 3*NumTargets;
			const int32 ScaleTargetIdx = ScaleTargets[ScaleIdx];
			
			const int32 ScaleXIdx = ScaleTargetIdx + 0*NumTargets;
			const int32 ScaleYIdx = ScaleTargetIdx + 1*NumTargets;
			const int32 ScaleZIdx = ScaleTargetIdx + 2*NumTargets;
			// Approximate using max dim weights
			const double CoupledWeight = FMath::Max3(TargetWeights(ScaleXIdx,0), TargetWeights(ScaleYIdx,0), TargetWeights(ScaleZIdx,0));
			const double AnchorWeight = FMath::Max3(TargetWeights(ScaleXIdx,1), TargetWeights(ScaleYIdx,1), TargetWeights(ScaleZIdx,1));
			
			const double wsum = CoupledWeight + AnchorWeight;
			const double M = (!FMath::IsNearlyZero(wsum)) ? 1.0 / wsum : 0.0;
			
			const double CoupledDelta = M * CoupledWeight * Deltas(RowIdx,1);
			const double AnchorDelta = M * AnchorWeight * Deltas(RowIdx,2);
			const double BiasDelta = Deltas(RowIdx, 0);
			
			return CoupledDelta + AnchorDelta + BiasDelta;
		};
	
	if (NumScales > 0)
	{
		// Clamp scale solve in range and reduce accordingly
		const int32 ScaleOffsetIdx = 3*NumTargets;
		for (int32 ScaleIdx = 0; ScaleIdx < NumScales; ++ScaleIdx)
		{
			const int32 ScaleRowIdx = ScaleOffsetIdx + ScaleIdx;
			const int32 ScaleTargetIdx = ScaleTargets[ScaleIdx];
			const int32 TargetNodeIdx = TargetContainer.GetNodeIndex(ScaleTargetIdx);
			
			const FNodeTargetFrameData& NodeFrameData = SolverContext.NodeData[TargetNodeIdx];
			const FNodeTargetDeltaData& NodeDeltaData = SolverContext.DeltaData[TargetNodeIdx];
			
			const double BaseAttachScale = NodeFrameData.BaseAttachScale;
			const double AttachScale = BaseAttachScale + NodeDeltaData.AccumDeltaScale;
			
			const double RowDelta = ComputeFinalScaleDelta(ScaleIdx);
			const double ScaleDeltaMax = SolveParams.AttachScaleLearningRate * AttachScale * SolveParams.DampingStepScale;
			const double ScaleDelta = FMath::Clamp(RowDelta, -ScaleDeltaMax,ScaleDeltaMax);
			const double ScaleLimit = SolveParams.AttachScaleMaxRange * BaseAttachScale;
			const double ClampedScale = FMath::Clamp(AttachScale + ScaleDelta, BaseAttachScale-ScaleLimit, BaseAttachScale+ScaleLimit);
			const double ApplyScaleDelta = ClampedScale - AttachScale;
			
			// Save Applied delta for the target
			SolveDeltas[ScaleTargetIdx].ScaleDelta = ApplyScaleDelta;
			// Update the position offsets with "fixed" scale deltas
			const Eigen::RowVector3d PinRow{0.0, ApplyScaleDelta, ApplyScaleDelta};
			Offsets -= Weights.row(ScaleRowIdx).transpose() * PinRow;
			Weights.col(ScaleRowIdx).setZero();
			Weights.row(ScaleRowIdx).setZero();
			Weights(ScaleRowIdx,ScaleRowIdx) = 1.0;
			
			bNeedSolveAgain = true;
		}
	}
	
	if (bApplyDamping)
	{
		// Damp position update for
		for (int32 TargetIdx = 0; TargetIdx < TargetContainer.NumTargets(); ++TargetIdx)
		{
			const int32 NodeIdx = TargetContainer.GetNodeIndex(TargetIdx);
			if (!SolverContext.NodeData[NodeIdx].bIsDamped)
			{
				continue;
			}
			
			// Clamp prop motion
			const FVector& PropVel = Velocity[NodeIdx];
			
			const FNodeTargetDeltaData& NodeDeltaData = SolverContext.DeltaData[NodeIdx];
			const double DampingLimit = SolveParams.AttachDampingRange * (1.0 + NodeDeltaData.AccumDeltaPos.Length()) * SolveParams.DampingStepScale;
			for (int32 Dim = 0; Dim < 3; ++Dim)
			{
				const int32 AttachIdx = Dim*NumTargets + TargetIdx;
				const double RowDelta = ComputeFinalRowDelta(AttachIdx);
				// PropVel is the source bone's displacement this frame (already frame-length scaled); the 0.01 floor is per 30 fps frame
				const double DampedDeltaMax = SolveParams.AttachDampingMotionRate * (0.01 * SolveParams.DampingStepScale + FMath::Abs(PropVel[Dim]));
				const double DampedDelta = FMath::Clamp(RowDelta, -DampedDeltaMax, DampedDeltaMax);
				const double TotalDampedDelta = FMath::Clamp(DampedDelta, -DampingLimit, DampingLimit);
				
				const Eigen::RowVector3d PinRow{0.0, TotalDampedDelta, TotalDampedDelta};
				Offsets -= Weights.row(AttachIdx).transpose() * PinRow;
				Weights.col(AttachIdx).setZero();
				Weights.row(AttachIdx).setZero();

				Offsets.row(AttachIdx) = PinRow;
				Weights(AttachIdx,AttachIdx) = 1.0;
				bNeedSolveAgain = true;
			}
		}
	}
	
	if (bNeedSolveAgain)
	{
		// Solve again for fixed scales
		Eigen::LLT<Eigen::MatrixXd> SubmatrixSolver = Weights.topLeftCorner(3*NumTargets, 3*NumTargets).selfadjointView<Eigen::Lower>().llt();
		Deltas.topRows(3*NumTargets) = SubmatrixSolver.solve(Offsets.topRows(3*NumTargets));
		// Deltas.topLeftCorner(3*NumTargets,2) = SubmatrixSolver.solve(Offsets.topLeftCorner(3*NumTargets,2));
	}
	
	for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
	{
		FVector TotalWeight = FVector::ZeroVector;
		for (int32 Dim = 0; Dim < 3; ++Dim)
		{
			const int32 DimOffsetIdx = NumTargets * Dim;
			TotalWeight[Dim] = TargetWeights.row(DimOffsetIdx+TargetIdx).sum();
		}

		// Do nonlinear saturation early so we have final-ish blendweight for further calcs
		SolveDeltas[TargetIdx].BlendWeight = FVector::Min(FVector::OneVector, TotalWeight*FMath::Clamp(SolveParams.BlendWeightScaleFactor, 0.0, 1.0));

		SolveDeltas[TargetIdx].PositionDelta = FVector{
			ComputeFinalRowDelta(0*NumTargets+TargetIdx),
			ComputeFinalRowDelta(1*NumTargets+TargetIdx),
			ComputeFinalRowDelta(2*NumTargets+TargetIdx),
		};
	}
}


// ----------------------------------
// Matrix weight builders


void BuildBlockDiagonalDeltas(
	Eigen::Ref<Eigen::MatrixXd> OutWeights,
	Eigen::Ref<Eigen::MatrixXd> OutOffsets,
	Eigen::Ref<Eigen::MatrixXd> OutTotalWeights,
	const TArray<FSolverNodeConstraint>& Constraints,
	const FRelativeConstraintsContext& SolverContext,
	const FRelativeConstraintSolverParams& SolveParams)
{
	// Setup block in block-diagonal weight matrix (also accumulate relevant offset rows)
	const FRelativeNodeTargetContainer& TargetContainer = SolverContext.TargetContainer;
	int32 NumTargets = TargetContainer.NumTargets();
	
	// Add Regularization for standard terms
	for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
	{
		// If prop damping prop targets use prop regularization
		int32 NodeIdx = TargetContainer.GetNodeIndex(TargetIdx);
		bool bAttachBone = SolverContext.GraphData.Nodes[NodeIdx].bAttachBone;
		const double TargetRegularization = bAttachBone ? SolveParams.AttachRegularization : SolveParams.BaseRegularization;
		for (int32 Dim=0; Dim < 3; ++Dim)
		{
			int32 OffsetIdx = NumTargets * Dim;
			OutWeights(TargetIdx+OffsetIdx, TargetIdx+OffsetIdx) = TargetRegularization;
		}
	}
	
	for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
	{
		// Add weight (on diagonal) for each effect edge and -weight for each effect pair (off-diagonal)
		// Also accumulate offsets for all effects regardless of target list
		FVector TargetAnchorOffset = FVector::ZeroVector;
		FVector TargetCoupledOffset = FVector::ZeroVector;
		TArrayView<const int32> EffectActiveEdgeNodes = TargetContainer.GetEffectActiveEdgeNodes(TargetIdx);
		for (int32 ActiveEdgeNodeIdx : EffectActiveEdgeNodes)
		{
			const FSolverNodeConstraint& NodeConstraint = Constraints[ActiveEdgeNodeIdx];
			if (FMath::IsNearlyZero(NodeConstraint.Weight))
			{
				continue;
			}
			
			// Flip lowest bit to get the opposite edgenode index
			const int32 OtherActiveIdx = TargetContainer.GetOtherActiveEdgeNodeIdx(ActiveEdgeNodeIdx);
			const int32 OtherEdgeNodeIdx = TargetContainer.GetEdgeNodeIdx(OtherActiveIdx);
			const int32 OtherEffectNodeIdx = SolverContext.GraphData.EdgeNodes[OtherEdgeNodeIdx].NodeIndex;
			const int32 EffectTargetIdx = TargetContainer.FindTargetIndex(OtherEffectNodeIdx);
			const bool bCoupledConstraint = (EffectTargetIdx != INDEX_NONE);
			
			// Add all diagonal weights
			for (int32 Dim=0; Dim < 3; ++Dim)
			{
				if (FMath::IsNearlyZero(NodeConstraint.WeightVec[Dim]))
				{
					continue;
				}
				
				int32 OffsetIdx = NumTargets * Dim;
				const double ConstraintWeight = NodeConstraint.Weight * NodeConstraint.WeightVec[Dim];
				OutWeights(TargetIdx+OffsetIdx, TargetIdx+OffsetIdx) += ConstraintWeight;
				
				// Coupled weights
				OutTotalWeights(TargetIdx+OffsetIdx, 0) += (bCoupledConstraint) ? ConstraintWeight : 0.0;
				OutTotalWeights(TargetIdx+OffsetIdx, 1) += (!bCoupledConstraint) ? ConstraintWeight : 0.0;
			}

			const FVector ConstraintOffset = NodeConstraint.Weight * NodeConstraint.WeightVec * NodeConstraint.Offset;
			TargetAnchorOffset +=  (!bCoupledConstraint) ? ConstraintOffset : FVector::ZeroVector;
			TargetCoupledOffset +=  (bCoupledConstraint) ? ConstraintOffset : FVector::ZeroVector;
			
			if (!bCoupledConstraint)
			{
				continue;
			}

			// Off-diagonal components for targets
			for (int32 Dim=0; Dim < 3; ++Dim)
			{
				if (FMath::IsNearlyZero(NodeConstraint.WeightVec[Dim]))
				{
					continue;
				}

				int32 OffsetIdx = NumTargets * Dim;
				OutWeights(TargetIdx+OffsetIdx, EffectTargetIdx+OffsetIdx) -= NodeConstraint.Weight * NodeConstraint.WeightVec[Dim];
			}
		}
		
		for (int32 Dim=0; Dim < 3; ++Dim)
		{
			int32 OffsetIdx = NumTargets * Dim;
			OutOffsets(TargetIdx+OffsetIdx, 0) += TargetCoupledOffset[Dim];
			OutOffsets(TargetIdx+OffsetIdx, 1) += TargetAnchorOffset[Dim];
		}
	}
}

void BuildCoupledScaling(
	Eigen::Ref<Eigen::MatrixXd> OutWeights,
	Eigen::Ref<Eigen::MatrixXd> OutOffsets,
	const TArray<FSolverNodeConstraint>& Constraints,
	const FRelativeConstraintsContext& SolverContext,
	const FRelativeConstraintSolverParams& SolveParams,
	const TArray<int32>& ScaleTargets)
{
	const FRelativeNodeTargetContainer& TargetContainer = SolverContext.TargetContainer;
	int32 NumTargets = TargetContainer.NumTargets();
	int32 NumScales = ScaleTargets.Num();
	const int32 ScaleOffsetIdx = 3*NumTargets;
	
	for (int32 ScaleIdx = 0; ScaleIdx < NumScales; ++ScaleIdx)
	{
		const int32 TargetIdx = ScaleTargets[ScaleIdx];
		
		// Scale-factor regularization term
		OutWeights(ScaleOffsetIdx+ScaleIdx, ScaleOffsetIdx+ScaleIdx) = SolveParams.AttachScaleRegularization;
		
		double TargetCoupledScaleOffset = 0.0;
		double TargetAnchorScaleOffset = 0.0;
		TArrayView<const int32> EffectActiveEdgeNodes = TargetContainer.GetEffectActiveEdgeNodes(TargetIdx);
		for (int32 ActiveEdgeNodeIdx : EffectActiveEdgeNodes)
		{
			const FSolverNodeConstraint& NodeConstraint = Constraints[ActiveEdgeNodeIdx];
			if (FMath::IsNearlyZero(NodeConstraint.Weight))
			{
				continue;
			}
			
			FVector RadialOffset = NodeConstraint.Radial;
			
			for (int32 Dim=0; Dim < 3; ++Dim)
			{
				const int32 DimOffsetIdx = NumTargets * Dim;
				// Coupled submatrix diagonals (dx_i -> dy_i) = sum(w_{i,s} * r_{i,s})[d]
				OutWeights(ScaleOffsetIdx+ScaleIdx,DimOffsetIdx+TargetIdx) += NodeConstraint.Weight * NodeConstraint.WeightVec[Dim] * RadialOffset[Dim];
				// Scale submatrix diagonals (dy_i -> dy_i) = sum(w_{i,s} * r_{i,s}^T * r_{i,s})
				OutWeights(ScaleOffsetIdx+ScaleIdx,ScaleOffsetIdx+ScaleIdx) += NodeConstraint.Weight * NodeConstraint.WeightVec[Dim] * RadialOffset[Dim] * RadialOffset[Dim];
			}
			
			const int32 OtherActiveIdx = TargetContainer.GetOtherActiveEdgeNodeIdx(ActiveEdgeNodeIdx);
			const int32 OtherEdgeNodeIdx = TargetContainer.GetEdgeNodeIdx(OtherActiveIdx);
			const int32 OtherEffectNodeIdx = SolverContext.GraphData.EdgeNodes[OtherEdgeNodeIdx].NodeIndex;
			int32 EffectTargetIdx = TargetContainer.FindTargetIndex(OtherEffectNodeIdx);
			const bool bCoupledConstraint = (EffectTargetIdx != INDEX_NONE);
			
			// Compute individual effect (x_s,y_s -> delta y_i) contributions to scale offset vector
			for (int32 Dim=0; Dim < 3; ++Dim)
			{
				const double ConstraintDimOffset = NodeConstraint.Weight * NodeConstraint.WeightVec[Dim] * NodeConstraint.Offset[Dim] * RadialOffset[Dim];
				TargetAnchorScaleOffset += (!bCoupledConstraint) ? ConstraintDimOffset : 0.0;
				TargetCoupledScaleOffset += (bCoupledConstraint) ? ConstraintDimOffset : 0.0;
			}
			
			if (!bCoupledConstraint)
			{
				continue;
			}
			
			int32 ScaleEffectIdx = ScaleTargets.Find(EffectTargetIdx);
			for (int32 Dim=0; Dim < 3; ++Dim)
			{
				const int32 DimOffsetIdx = NumTargets * Dim;
				// Coupled-submatrix off-diagonal (dx_s -> dy_i) = -(w_{i,s} * r_{i,s})[d]
				OutWeights(ScaleOffsetIdx+ScaleIdx,DimOffsetIdx+EffectTargetIdx) -= NodeConstraint.Weight * NodeConstraint.WeightVec[Dim] * RadialOffset[Dim];
				
				if (ScaleEffectIdx != INDEX_NONE)
				{
					const FSolverNodeConstraint& OtherNodeConstraint = Constraints[OtherActiveIdx];
					// NOTE: Currently rescale by attach scale at computation time
					double PartialRadialDot = RadialOffset[Dim] * OtherNodeConstraint.Radial[Dim];
					// Scale submatrix off-diagonals (dy_s -> dy_i) = -(w_{i,s} * r_{i,s}^T * r_{s,i})
					OutWeights(ScaleOffsetIdx+ScaleIdx, ScaleOffsetIdx+ScaleEffectIdx) -= NodeConstraint.Weight * NodeConstraint.WeightVec[Dim] * PartialRadialDot;
				}
			}
		}
		
		// NOTE: Accumulator offset moved to main-solver loops to properly work with split offset data
		OutOffsets(ScaleOffsetIdx+ScaleIdx, 0) += TargetCoupledScaleOffset;
		OutOffsets(ScaleOffsetIdx+ScaleIdx, 1) += TargetAnchorScaleOffset;
	}
}


void ApplyConstraintDeltas(
	FRelativeConstraintsContext& SolverContext,
	const TArray<FRelativeConstraintSolveResult>& SolveDeltas,
	const TArray<FVector>& TargetOriginLocs)
{
	FPoseOverlay& OutPoseOverlay = SolverContext.TargetPose;
	const TArray<FNodeTargetFrameData>& NodeFrameData = SolverContext.NodeData;
	const FRelativeNodeTargetContainer& TargetContainer = SolverContext.TargetContainer;
	int32 NumTargets = TargetContainer.NumTargets();
	
	// Setup size of SolveDeltas
	for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
	{
		const FVector& BlendWeight = SolveDeltas[TargetIdx].BlendWeight;
		const FVector& PosDelta = SolveDeltas[TargetIdx].PositionDelta;
		const double ScaleDelta = SolveDeltas[TargetIdx].ScaleDelta;
		int32 TargetNodeIdx = TargetContainer.GetNodeIndex(TargetIdx);
		ensure(TargetNodeIdx != INDEX_NONE);

		if (FMath::IsNearlyZero(BlendWeight.GetMax()))
		{
			continue;
		}
		
		int32 TargetSkelIdx = NodeFrameData[TargetNodeIdx].TargetSkelIndex;
		ensure(TargetSkelIdx != INDEX_NONE);
		
		FTransform& UpdateTfm = OutPoseOverlay.OverlayTransform(TargetSkelIdx);
		
		const FVector OriginLoc = TargetOriginLocs[TargetIdx];
		const FVector BoneLoc = UpdateTfm.GetLocation();
		const FVector UpdateLoc = BoneLoc + PosDelta;
		FVector GoalLoc = FMath::Lerp(OriginLoc, UpdateLoc, BlendWeight);
		
		UpdateTfm.SetLocation(GoalLoc);
		
		if (!FMath::IsNearlyZero(ScaleDelta))
		{
			// TODO: Verify this is equivalent to previous
			double AttachScale = UpdateTfm.GetScale3D().X;
			double UpdateScale = AttachScale + ScaleDelta;
			UpdateTfm.SetScale3D(FVector(UpdateScale));
		}
	}
}

// Frame rate the per-frame gains and step sizes are tuned at
static constexpr double ReferenceFPS = 30.0;

double TimeStepGain(const double RefFPSGain, const double DeltaTime)
{
	return 1.0 - FMath::Pow(1.0 - FMath::Clamp(RefFPSGain, 0.0, 1.0), FMath::Max(DeltaTime, 0.0) * ReferenceFPS);
}

double TimeStepScale(const double DeltaTime)
{
	return DeltaTime * ReferenceFPS;
}

double DampedPushOutGain(const double PropDampingWithPushOut, const double DeltaTime)
{
	// Push-out is only 0.25 stored per 30 fps frame, for smoothness
	return (PropDampingWithPushOut > 0.0) ? TimeStepGain(0.25 * PropDampingWithPushOut, DeltaTime) : 0.0;
}

void UpdateConstraintNodeDeltas(
	FRelativeConstraintsContext& SolverContext,
	const TArray<FRelativeConstraintSolveResult>& SolveDeltas,
	const TArray<FVector>& IntersectDeltas,
	const TArray<FNodeFloorResult>& NodeFloorResults,
	const double InvSourceScale)
{
	TArray<FNodeTargetDeltaData>& OutDeltaData = SolverContext.DeltaData;
	
	const TArray<FTransform>& SourcePose = SolverContext.SourcePose;
	const FPoseOverlay& TargetPoseOverlay = SolverContext.TargetPose;
	const TArray<FNodeTargetFrameData>& NodeFrameData = SolverContext.NodeData;
	const FRelativeNodeTargetContainer& TargetContainer = SolverContext.TargetContainer;
	int32 NumTargets = TargetContainer.NumTargets();
	
	// Update source/target node velocities
	for (int32 NodeIdx=0; NodeIdx<NodeFrameData.Num(); ++NodeIdx)
	{
		// Keep these around to update anchor pos
		const FVector PrevSourceLoc = OutDeltaData[NodeIdx].PrevSourceLocation;
		const FVector PrevAnchorLoc = OutDeltaData[NodeIdx].AnchorLocation;
		
		int32 SourceBoneIdx = NodeFrameData[NodeIdx].SourceSkelIndex;
		int32 TargetBoneIdx = NodeFrameData[NodeIdx].TargetSkelIndex;
		
		const bool bValidSourceBone = SourcePose.IsValidIndex(SourceBoneIdx);
		const bool bValidTargetBone = TargetPoseOverlay.GetBasePose().IsValidIndex(TargetBoneIdx);
		
		// TODO: Did we need updating on only valid source/target or just update only on both valid?
		if (!bValidSourceBone || !bValidTargetBone)
		{
			continue;
		}
		
		const FVector SourceBoneLoc = SourcePose[SourceBoneIdx].GetLocation();
		const FQuat SourceBoneRot = SourcePose[SourceBoneIdx].GetRotation();
		// Update pos for next frame here
		OutDeltaData[NodeIdx].PrevSourceLocation = SourceBoneLoc;
		OutDeltaData[NodeIdx].PrevSourceRotation = SourceBoneRot;
		
		// Update target pos
		const FVector TargetBoneLoc = TargetPoseOverlay[TargetBoneIdx].GetLocation();
		OutDeltaData[NodeIdx].PrevTargetLocation = TargetBoneLoc;
		
		// Update anchor pos
		const double Alpha = NodeFloorResults[NodeIdx].PlantWeight;
		const FVector SourceDelta = InvSourceScale * (SourceBoneLoc - PrevSourceLoc);
		const FVector AnchorExrapPos = SourceDelta + PrevAnchorLoc;
		OutDeltaData[NodeIdx].AnchorLocation = FMath::Lerp(TargetBoneLoc, AnchorExrapPos, Alpha);
	}
	
	// Update target accumulators/intersect delta
	for (int32 TargetIdx = 0; TargetIdx < NumTargets; ++TargetIdx)
	{
		const FVector& BlendWeight = SolveDeltas[TargetIdx].BlendWeight;
		const FVector& PosDelta = SolveDeltas[TargetIdx].PositionDelta;
		const double ScaleDelta = SolveDeltas[TargetIdx].ScaleDelta;
		int32 TargetNodeIdx = TargetContainer.GetNodeIndex(TargetIdx);
		ensure(TargetNodeIdx != INDEX_NONE);
		
		OutDeltaData[TargetNodeIdx].PrevIntersectDelta = (!IntersectDeltas.IsEmpty()) ? IntersectDeltas[TargetIdx] : FVector::ZeroVector;

		if (NodeFrameData[TargetNodeIdx].bAccumulateDelta)
		{
			// Damping needs fast accumulation to handle proportion diffs
			// TODO: Find a generalization/better way to estimate fixed offsets for proportion differences
			const FVector AccumWeight = (NodeFrameData[TargetNodeIdx].bIsDamped) ? FVector::OneVector : BlendWeight;
			OutDeltaData[TargetNodeIdx].AccumDeltaPos += AccumWeight * PosDelta;
			OutDeltaData[TargetNodeIdx].AccumDeltaScale += ScaleDelta;
		}
	}
}
