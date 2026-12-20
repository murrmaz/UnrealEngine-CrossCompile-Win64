// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "PoseOverlay.h"
#include "RelativeBodyAnimAttributes.h"
#include "RelativeBodyAnnotation.h"
#include "RelativeBodyNotifyDataHelper.h"
#include "RelativeBodyVolumeDebugHelpers.h"
#include "RelativeConstraintsDebugHelpers.h"
#include "RelativeConstraintTypes.h"
#include "RelativeEffectorTypes.h"
#include "RelativePinTypes.h"
#include "RelativePoleVectorHelpers.h"
#include "Retargeter/IKRetargetOps.h"
#include "Retargeter/RetargetOps/PinBoneOp.h"
#include "Retargeter/RetargetOps/RetargetOpUtils.h"

#include "RelativeIKOp.generated.h"

#define UE_API RELATIVEIKOP_API

#define LOCTEXT_NAMESPACE "RelativeIKOp"

struct FIKRigGoal;
struct FResolvedBoneChain;
struct FIKRetargetRunIKRigOp;
struct FIKRetargetRelativeIKOp;
class UAnimSequence;
class UPhysicsAsset;
class USceneComponent;
class USkeletalMeshComponent;

#if WITH_EDITORONLY_DATA
USTRUCT()
struct FDebugAttachMesh
{
	GENERATED_BODY()
	
	// The bone on target skeleton to attach to
	UPROPERTY(EditAnywhere, Category="Debug", meta=(ReinitializeOnEdit, NotOverrideable))
	FBoneReference TargetBone;
	
	// The skeletal mesh to attach
	UPROPERTY(EditAnywhere, Category="Debug", meta=(ReinitializeOnEdit, NotOverrideable))
	TObjectPtr<USkeletalMesh> SkeletalMesh;

	// Attachment translation offset
	UPROPERTY(EditAnywhere, Category="Debug", meta=(ReinitializeOnEdit, NotOverrideable))
	FVector OffsetTranslation = FVector::ZeroVector;

	// Attachment rotation offset
	UPROPERTY(EditAnywhere, Category="Debug", meta=(ReinitializeOnEdit, NotOverrideable))
	FQuat OffsetRotation = FQuat::Identity;
};
#endif

USTRUCT(BlueprintType, meta = (DisplayName = "Relative IK Settings"))
struct FIKRetargetRelativeIKOpSettings : public FIKRetargetOpSettingsBase
{
	GENERATED_BODY()

	UE_API virtual const UClass* GetControllerType() const override;

	UE_API virtual void CopySettingsAtRuntime(const FIKRetargetOpSettingsBase* InSettingsToCopyFrom) override;
	
#if WITH_EDITOR
	UE_API virtual USkeleton* GetSkeleton(const FName InPropertyName) override;
#endif //WITH_EDITOR
	
	// Alpha blend for op relative ik goal adjustments
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Op Settings", meta=(ClampMin = "0", ClampMax = "1"))
	double OpBlendAlpha = 1.0;

	// Source physics asset for retargeting relative body pair vertices
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Body Volumes", meta=(ReinitializeOnEdit))
	TObjectPtr<UPhysicsAsset> SourcePhysicsAssetOverride;
	
	// Target mesh physics asset for retargeting relative body pair vertices
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Body Volumes", meta=(ReinitializeOnEdit))
	TObjectPtr<UPhysicsAsset> TargetPhysicsAssetOverride;
	
	// Target mesh physics asset for Intersect push out
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Body Volumes", meta=(ReinitializeOnEdit))
	TObjectPtr<UPhysicsAsset> IntersectPhysicsAssetOverride;

	// TODO: Remove body mapping
	// Physics body source -> target name mapping 
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Source Target Mapping", meta=(ReinitializeOnEdit))
	TMap<FName,FName> BodyMapping;
	
	// Moving effector node volumes list (source/target)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Effector Nodes", meta=(ReinitializeOnEdit, TitleProperty="BoneName"))
	TArray<FRelativeNodeSettingEntry> EffectorVolumes;
	
	// Static tracking node volumes list (source/target)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracking Nodes", meta=(ReinitializeOnEdit, TitleProperty="BoneName"))
	TArray<FRelativeNodeSettingEntry> TrackingVolumes;
	
	// Effector-effector edges list (e.g. hand-hand)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Edges", meta=(ReinitializeOnEdit, TitleProperty="{EffectorA} -> {EffectorB}"))
	TArray<FEffectorEffectorEdge> EffectorEffectorEdges;
	
	// List of bones to pin. Should include all attach bones that may be affected by relative ik bake data 
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attach Bones", meta=(ReinitializeOnEdit, TitleProperty="BoneName"))
	TArray<FPinBoneSettings> PinPropBones;
	
	// List of bones (in prop attach skeletons) to try to pin if close
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attach Bones", meta=(ReinitializeOnEdit, TitleProperty="BoneName"))
	TArray<FPinExtraBone> PinExtraBones;
	
	// Confidence weighting on static/fallback bounds for all pin relationships
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Attach Bones", meta=(ClampMin = "0", ClampMax = "1"))
	float PinBoundsConfidence = 1.0f; 
	
	// Ground plane constraint weight
	UPROPERTY(Transient, EditAnywhere, BlueprintReadWrite, Category = "Ground Plane", meta=(ClampMin = "0", ClampMax = "1"))
	double GroundConstraintWeight = 1.0;
	
	// Ground plane space (world or component)
	UPROPERTY(Transient, EditAnywhere, BlueprintReadWrite, Category = "Ground Plane")
	EGroundPlaneSpace GroundPlaneSpace = EGroundPlaneSpace::WorldSpace;
	
	// Generalized ground plane direction
	UPROPERTY(Transient, EditAnywhere, BlueprintReadWrite, Category = "Ground Plane")
	FQuat GroundOrientation = FQuat::Identity;
	
	// Generalized ground plane offset from origin
	UPROPERTY(Transient, EditAnywhere, BlueprintReadWrite, Category = "Ground Plane")
	FVector GroundOffset = FVector::ZeroVector;
	
	// Enable foot (and other effector) planting
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Planting", meta=(ClampMin = "0", ClampMax = "1"))
	bool bRunPlanting = true;
	
	// Max alpha toward matching source tangential velocity, at floor weight = 1 (keeps a hard-lock-free wiggle margin)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Planting", meta=(ClampMin = "0", ClampMax = "1"))
	double FloorPlantPredictionRate = 0.9;
	
	// Weight multiplier relative to vertical floor weighting
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Planting", meta=(ClampMin = "0", ClampMax = "2"))
	double FloorPlantWeightMultiplier = 1.0;
	
	// Source floor planting bias (how much to bias towards source vs. target plant floor weight)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Planting", meta=(ClampMin = "0", ClampMax = "1"))
	double SourcePlantWeightBlend = 0.75;

	// Maximum distance for which prop-floor info is baked
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params", meta=(ClampMin = "0.1"))
	double FloorThreshold = 50.0;
	
	// Maximum distance for which prop-floor info is baked
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params", meta=(ClampMin = "0.0"))
    double FloorConstraintScalar = 10.00;
	
	// Maximum distance for which body pair info is baked
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params", meta=(ClampMin = "0.1"))
	double DistanceThreshold = 70.00;

	// DistHalfPointLambda*DistanceThreshold is the place where distance weight value be 0.5
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params", meta=(ClampMin = "0.01", ClampMax = "0.99"))
	double DistHalfPointLambda = 0.15;

	// DistHalfPointLambda*DistanceThreshold is the place where distance weight value be 0.5
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params")
	EDistanceWeightMode DistanceWeightMode = EDistanceWeightMode::Quadratic;

	// Bias feasibility distance weighting relative to distance threshold (+ increase target feasibility/- reduced target feasibility)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params")
	double FeasibilityLengthBias = 0.0;

	// IK Goal normalization (internally multiplied by total of contribution weights)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params", meta=(ClampMin = "0", ClampMax = "1"))
	double ContributionSumWeight = 1.0;

	// Frames of temporal smoothing of body pair verts (0 is no smoothing)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params", meta=(ClampMin = "0", ClampMax = "60"))
	int32 TemporalSmoothingRadius = 5;
	
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params")
	bool AdaptiveTemporalSmoothing = false;

	// Ignore source scaling when computing relative distance relationships
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params")
	bool bIgnoreSourceScale = true;
	
	// Regularization additive constant for stabilizing multibone solve, the higher the body bones will stay at original position
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params", meta=(ClampMin = "0.000001"))
	double MultiBoneRegularization = 0.001;
	
	// Regularization additive constant for stabilizing prop bone position, the higher the prop bones will stay at original position
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Solver Params", meta=(ClampMin = "0.000001"))
	double PropBoneRegularization = 0.001;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Importance Weight")
	bool bApplyImportanceWeighting = true;
	
	// Alpha to manually control importance weight
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Importance Weight",  meta=(ClampMin="0.0", ClampMax="1.0"))
	float ImportanceWeightBlend = 1.0f;
	
	// Start amplifying weight at this distance (close-ish to prop)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Importance Weight", meta=(ClampMin = "1.0"))
	double AmplifyCloseThreshold = 5.0;

	// Max weight increase cap distance (very close to prop)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Importance Weight", meta=(ClampMin = "0.1"))
	double AmplifyCloseDistance = 3.0;

	// Bias feasibility distance weighting relative to distance threshold (+ increase target feasibility/- reduced target feasibility)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Importance Weight", meta=(ClampMin = "1.0", ClampMax = "20.0"))
	double AmplifyScale = 6.0;
	
	// Add Props damping as a parameter for optimization
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Prop Damping")
	bool bSolveWithPropDamping = false;
	
	// Add Props damping as a parameter for optimization
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Prop Damping", meta=(ClampMin = "0", ClampMax = "1"))
	double PropDampingWithPushOut = 0.0;
	
	// Props Damping change ratio which allow to change per frame
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Prop Damping", meta=(ClampMin = "0.0001", ClampMax = "10"))
	double PropDampingLearningRate = 0.1;
	
	// Props damping change range is [+-]PropDampingRange*(1+PropVelocity)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Prop Damping", meta=(ClampMin = "0", ClampMax = "10"))
	double PropDampingRange = 0.25;
		
	// Add Props scale as a parameter for optimization
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Prop Scaling")
	bool bSolveWithPropScale = false;
	
	// Props scalar change ratio which allow to change per frame
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Prop Scaling", meta=(ClampMin = "0.0001", ClampMax = "10"))
	double PropScalarLearningRate = 0.001;
	
	// Test Parameter for prop scalar range allow to change, it will clamp prop scalar between [PinPropBone.Propscalar-PropScalarRange, PinPropBone.Propscalar+PropScalarRange]
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Prop Scaling", meta=(ClampMin = "0", ClampMax = "10"))
	double PropScalarRange = 0.25;
	
	// Regularization additive constant for stabilizing prop bone scalar, the higher the prop bones will stay at original Propscalar set in PinPropBone Settings 
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Prop Scaling", meta=(ClampMin = "0.001"))
	double PropScalarDamping = 500;
	
	// Enable collision push out for IK Goals and attach (pin) bones
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection")
	bool bEnableIntersectPushOut = true;
	
	// Enable Prop Body Collision
	// NOTE: If animation is annotated this will only collide if prop has a Physics Asset
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection")
	bool bEnablePropCollision = false;

	// Enable Prop Floor Collision
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection")
	bool bEnablePropFloorPushout = true;
	
	// Whether to automatically adjusts the collision pair when the source already has a collision. It's character Body only for now, not for props
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0", ClampMax = "1"))
	double PushOutBlendIfSourceHasCollision = 1.0;
	
	// TODO: Move to average delta-dir approach?
	// Iteration count for the intersect push-out loop
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0", ClampMax = "10"))
	int32 IntersectPushOutIter = 1;
	
	// Max distance to glue bodies (very close to a body)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0.01"))
	float GlueThreshold = 5;
	
	// Distance from glue threshold to blend glue bodies (pretty close to a body)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0.01"))
	float GlueBlendBandwidth = 15;
	
	// Total intersect offset blend weight (0 - no intersect offset, 1 - full deintersection offset)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0.01"))
	float IntersectOffsetScale = 1;
	
	// Blend weight for BOTH prop-body AND body-body intersections (0 - no intersect offset, 1 - full deintersect)
	// NOTE: Setting to 0 will allow only prop-floor intersection pushout
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0", ClampMax = "1"))
	float BodyPropIntersectOffsetScale = 1;
	
	// Blend weight for Body-Body intersections (0 - no body intersect offset, 1 - full body deintersect)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0", ClampMax = "1"))
	float BodyIntersectOffsetBlend = 1;
	
	// Blend weight for Prop-Body intersections (0 - no prop intersect offset, 1 - full prop deintersect)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0", ClampMax = "1"))
	float PropIntersectOffsetBlend = 1;
	
	// Blend weight for Prop-Floor intersections (0 - no prop-floor intersect offset, 1 - full prop-floor deintersect)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0", ClampMax = "1"))
	float PropFloorIntersectOffsetBlend = 1;
	
	// Blend weight for Body-Floor intersections (0 - no prop-floor intersect offset, 1 - full prop-floor deintersect)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0", ClampMax = "1"))
	float BodyFloorIntersectOffsetBlend = 1;
	
	// Exponential dead-blend smoothing against prediction (share blended per 30 fps frame)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(ClampMin = "0.05", ClampMax = "1"))
	double IntersectBlendRate = 0.25;
	
	// Bone names with attached physics bodies to do trivial intersection against
	// **NOTE: Only Sphere, Capsule and Box bodies currently supported**
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Intersection", meta=(NotOverrideable))
	TArray<FName> IntersectBodies;
	
	// Enable pole-vector based de-intersect for e.g. elbows
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pole Vectors")
	bool bEnablePoleVectorPush = false;
	
	// Blend weight for pole vector de-intersect
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pole Vectors", meta=(ClampMin="0.0", ClampMax="1.0"))
	float PoleVectorBlend = 1.0f;
	
	// Settings for pole-vector de-intersect
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pole Vectors", meta=(ReinitializeOnEdit,TitleProperty="BodyName"))
	TArray<FIKRelativePoleVectorSettings> PoleVectorSettings;

	// Required rotation angle (degrees) at/below which pole-vector push-out uses the angle as-is.
	// Large angles mean the escape direction is nearly opposite the limb's current pole direction, which
	// both makes the resulting rotation visually large and sits close to the atan2 branch cut, where small
	// per-frame changes in intersection direction can make the computed angle jump/noise.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pole Vectors", meta=(ClampMin="0.0", ClampMax="180.0"))
	float PoleVectorFadeStartAngle = 90.0f;

	// Angle (degrees) that PoleVectorFadeStartAngle..180 compresses onto: angles beyond the start
	// threshold still get a bounded, safe rotation (not zeroed out), saturating here instead of growing
	// toward the unstable 180 wraparound point.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pole Vectors", meta=(ClampMin="0.0", ClampMax="180.0"))
	float PoleVectorFadeEndAngle = 165.0f;

	// Chain stretch ratio (current end-to-end distance / rest-pose rigid-bone reach) at/below which
	// pole-vector push-out is applied at full strength. Can exceed 1.0 if an earlier retarget op (e.g.
	// Stretch Chain) lengthens this chain's bones past rest length to compensate for source/target
	// proportion differences -- 1.0 is not a hard ceiling here.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pole Vectors", meta=(ClampMin="0.0", ClampMax="2.0"))
	float PoleVectorStretchFadeStartRatio = 0.9f;

	// Chain stretch ratio at/above which pole-vector push-out is fully faded out (0 contribution). A
	// nearly-straight (or stretched past rest length) limb has ~zero (or negative) rotational leverage,
	// and the pole direction itself becomes numerically ill-defined right as the chain approaches full
	// extension -- unlike the angle fade above, there's no useful bounded correction to preserve here.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Pole Vectors", meta=(ClampMin="0.0", ClampMax="2.0"))
	float PoleVectorStretchFadeEndRatio = 1.2f;

	// TODO: Should all of this be editoronly?
	// Draw source and target body pair relationships for current animation
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Debug")
	bool bDebugDrawBodyPairs = false;

	// Draw full retarget space (quad) pair relationships
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Debug", meta=(NotOverrideable))
	TArray<FName> DebugFullRetargetPairBones;

	// Draw each pair's goal contribution (white) and show weighted final goal location (yellow)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Debug")
	bool bDebugDrawGoalContributions = false;

	// Draw retarget pair-line for each pair contribution 
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Debug")
	bool bDebugDrawRetargetVertAverages = false;

	// Display source and target volume bodies for baked/runtime data
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Debug")
	bool bDebugDrawPhysicsBodies = false;

	// Show body-local transform setup (like baked verts)
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Debug")
	bool bDebugDrawBodyTransforms = false;
	
#if WITH_EDITORONLY_DATA
	// Debug-only prop meshes to test runtime pin-attach
	UPROPERTY(EditAnywhere, Category = "Debug", meta=(ReinitializeOnEdit,NotOverrideable))
	TArray<FDebugAttachMesh> DebugAttachMeshes;
#endif

	// Run runtime baking only even if there exists baked data
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Debug")
	bool bDebugUseRunTimeOnly = false;
	
	// Run op and display debug info but DON'T update IK Goals
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Debug")
	bool bDryRun = false;


	// DO NOT CHANGE
	// HACK: Used for runtime emote resets to force reset on start of new emote
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Test Features")
	bool bResetAnimStart = false;
	
	// Read annotation from notifies instead of attributes
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Test Features")
	bool bUseNotifyAnnotations = false;
	
	// Apply 1-euro-like runtime constraint smoothing
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Test Features")
	bool bApplyAdaptiveRuntimeConstraintSmoothing = true;
	
	// 1-euro filter settings
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Test Features")
	FOneEuroFilterSettings RuntimeConstraintSmoothSettings = {0.7, 10.0, 15.0};
	
	// Apply prop pin post-solve
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Test Features")
	bool bApplyPostSolvePinning = true;
	
	// Blend from relative ik pin bone to source location
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Test Features", meta=(ClampMin = "0", ClampMax = "1"))
	double BlendPinsToSource = 0.0;
	
	// TODO: This should properly be fixed by stopping stripping of source scale in IKR
	// Alpha for applying source-scales in pins inside solver
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Test Features", meta=(ClampMin = "0", ClampMax = "1"))
	double ApplySourcePinScaleInSolve = 0.0;
	
	// Quadratic smooth-min parameter in cm
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Test Features", meta=(ClampMin = "0.1", ClampMax = "20"))
	double SmoothMinK = 5.0;
};

// TODO: Eval this approach for whether it's worth the boilerplate
// This is a helper for trying to access settings components (e.g. weight) from multiple different settings lists
template<typename TSettingsType, typename TSettingsFieldEnum, typename TEntryType>
struct FNodeSettingsMapping
{
	using TAccessorFuncPtr = const TEntryType*(*)(const TSettingsType&, TSettingsFieldEnum, int32);
	TAccessorFuncPtr Accessor = nullptr;
	
	using FSettingsEntry = TPair<TSettingsFieldEnum, int32>;
	TArray<FSettingsEntry> NodeSettingsEntries;
	
	// Clear all nodesettings entries
	void Reset(uint32 NewSize = 0) {NodeSettingsEntries.Reset(NewSize);}
	
	// Access mapping from nodes -> 1 or more settings field entries (e.g. tracking/effectors/pins)
	const TEntryType* GetSettingsEntry(const TSettingsType& InSettings, int32 NodeIdx)
	{
		if (!Accessor || !NodeSettingsEntries.IsValidIndex(NodeIdx) || NodeSettingsEntries[NodeIdx].Value == INDEX_NONE)
		{
			return nullptr;
		}
		
		return Accessor(InSettings, NodeSettingsEntries[NodeIdx].Key, NodeSettingsEntries[NodeIdx].Value);
	}
};

USTRUCT(BlueprintType, meta = (DisplayName = "Relative IK Goals"))
struct FIKRetargetRelativeIKOp : public FIKRetargetOpBase
{
	GENERATED_BODY()
	
	UE_API virtual bool Initialize(
		const FIKRetargetProcessor& InProcessor,
		const FRetargetSkeleton& InSourceSkeleton,
		const FTargetSkeleton& InTargetSkeleton,
		const FIKRetargetOpBase* InParentOp,
		FIKRigLogger& InLog) override;
	
	UE_API virtual void Run(
		FIKRetargetProcessor& InProcessor,
		const double InDeltaTime,
		const TArray<FTransform>& InSourceGlobalPose,
		TArray<FTransform>& OutTargetGlobalPose) override;

	UE_API virtual void RunAfterParent(FIKRetargetProcessor& InProcessor,
		const double InDeltaTime,
		const TArray<FTransform>& InSourceGlobalPose,
		TArray<FTransform>& OutTargetGlobalPose) override;

	UE_API virtual void AnimGraphPreUpdateMainThread(USkeletalMeshComponent& SourceMeshComponent, USkeletalMeshComponent& TargetMeshComponent) override;
	
	UE_API virtual void OnPlaybackReset() override;

	UE_API virtual void OnAddedToStack(const UIKRetargeter* InRetargetAsset, const FIKRetargetOpBase* InParentOp) override;

	UE_API virtual FIKRetargetOpSettingsBase* GetSettings() override;
	
	UE_API virtual const UScriptStruct* GetSettingsType() const override;
	
	UE_API virtual const UScriptStruct* GetType() const override;
	
	UE_API virtual const UScriptStruct* GetParentOpType() const override;

	UE_API virtual void OnParentReinitPropertyEdited(const FIKRetargetOpBase& InParentOp, const FPropertyChangedEvent* InPropertyChangedEvent) override;
	
#if WITH_EDITOR
	UE_API virtual void DebugDraw(
		FPrimitiveDrawInterface* InPDI,
		const FTransform& InSourceTransform,
		const FTransform& InComponentTransform,
		const double InComponentScale,
		const FIKRetargetDebugDrawState& InEditorState) const override;

	virtual bool HasDebugDrawing() override { return true; };
	
	UE_API virtual void UpdateFromAnimSequence(UAnimSequence* Sequence, float FrameTime) override;
#endif //WITH_EDITOR
	
	UPROPERTY()
	FIKRetargetRelativeIKOpSettings Settings;

private:
	// Set up bone chains for feasibility lookup
	void InitializeBoneChainInfo(const FIKRetargetProcessor& InProcessor, const FIKRetargetRunIKRigOp* ParentRigOp);
	// Initialize source/target skeleton ref pose data for delta computations 
	void InitializeSkelInfo(const FRetargetSkeleton& InSourceSkeleton, const FTargetSkeleton& InTargetSkeleton);
	// Initialize static data required for bone-pinning per-frame, called from Initialize()
	void InitializePinData(const FIKRetargetProcessor& Processor);
	// Initialize runtime-based graph from effector/tracking volumes
	void InitializeRuntimeGraph(const FIKRetargetProcessor& Processor, const FIKRetargetRunIKRigOp* ParentRigOp);
	// Initialize (currently only runtime) volume entries (NOTE: Must be after graph init)
	void InitializeRuntimeVolumes(const FIKRetargetProcessor& Processor);
	
	// Setup pin bone transforms for pins that are relative ik targets
	void PreupdatePins(FPoseOverlay& OutPoseOverlay, const FIKRetargetProcessor& Processor, const TArray<FTransform>& SourcePose, const FQuat& RootRefDelta);
	
	// Apply (user) edge weights
	void ApplyEdgeWeights(const FRelativeBodyGraphData& GraphData);
	
	// Setup runtime data for relik pairs
	void SetupNodeFrameData(const FRelativeBodyGraphData& GraphData, const FIKRetargetProcessor& Processor, const TArray<FTransform>& SourcePose, const FPoseOverlay& PoseOverlay);
	// Possibly reset node delta data
	void SetupNodeDeltaData(const FRelativeBodyGraphData& GraphData, const TArray<FTransform>& SourcePose);
	// Setup relik target data
	void SetupRelativeIKTargets(const FRelativeBodyGraphData& GraphData, const FIKRetargetProcessor& Processor);
	// Update chain info for nodes that can be targets
	void UpdateNodeChainInfo(const FPoseOverlay& TargetPose, int32 NodeIdx, FName TargetBoneName);

	// Apply single/multibody pushout (pose overlay in/out)
	void IntersectPushOut(const FRelativeBodyGraphData& GraphData, const TArray<FNodeFloorResult>& FloorResults, FPoseOverlay& OutPoseOverlay,FIKRetargetProcessor& Processor, const TArray<FTransform>& InSourceGlobalPose, double DeltaTime);

	// Post-solve: rotate chains about their root->end axis to push pole bodies out of the intersect bodies
	void PoleVectorPushOut(const FIKRetargetProcessor& Processor, TArray<FTransform>& OutTargetGlobalPose);

	// Compute blended goal or attach bone locations for all solve targets
	void LoadTargetLocations(TArray<FVector>& OutTargetLocs, const TArray<FIKRigGoal>& IKGoals);
	
	// Compute runtime nearest (or approximation) for all graph edges
	void ComputeRuntimePairData(FRelativeBodyFrameData& PairData, const FRelativeBodyGraphData& GraphData, const TArray<FTransform>& SourcePose, double SourceScale, double DeltaTime);
	
	// Get source runtime node volume(s) as arrayview (can be more than one in the case of pins)
	TConstArrayView<FRelativeBodyVolumeShape> GetSourceRuntimeVolumes(int32 NodeIdx) const;
	// Get target runtime node volume(s) as arrayview
	TConstArrayView<FRelativeBodyVolumeShape> GetTargetRuntimeVolumes(int32 NodeIdx) const;
	
	// Semi-generalized access setup for multiple settings pieces
	enum class EWeightSettings : uint8 {SettingsTracking, SettingsEffector, SettingsPin};
	static const double* GetSettingsWeight(const FIKRetargetRelativeIKOpSettings& Settings, EWeightSettings SettingsGroup, int32 SettingsIdx);
	const double* GetNodeSettingsWeight(int32 NodeIdx);

	// Per-node body-body intersect push-out weight (Tracking/Effector only, used by IntersectPushOut)
	static const double* GetSettingsPushOutWeight(const FIKRetargetRelativeIKOpSettings& Settings, EWeightSettings SettingsGroup, int32 SettingsIdx);
	const double* GetNodePushOutWeight(int32 NodeIdx);

	// Update IK goal targets from pose overlay
	void UpdateIKGoalTargets(TArray<FIKRigGoal>& OutIKGoals, const FPoseOverlay& PoseOverlay, const TArray<FVector>& TargetOriginLocs);
	
	// Setup pin bounds/volume data from attached components (currently runtime-only)
	void UpdateAttachPinData(const USkeletalMeshComponent& SourceMeshComponent, const USkeletalMeshComponent& TargetMeshComponent);
	
	// Make pairs list for end effectors->chains for lookups from bone chains
	static void MakeEndEffectorChainPair(TArray<TPair<FName,const FResolvedBoneChain*>>& EffectorChainMap, const FIKRetargetProcessor& Processor, const FIKRetargetRunIKRigOp* ParentRigOp, ERetargetSourceOrTarget SourceOrTarget);

	FName ApplyBodyMap(FName BodyName) const;
	
	// Possibly drop weight on floor node if it's upside down
	void VerifyFloorNode(const FRelativeBodyGraphData& GraphData);
	// Get generalized floor data
	void GetFloorData(FQuat& FloorOrient, FVector& OutFloorOffset) const;
	void UpdateFloorData(const FTransform& WorldTfm);

	// Notify-annotation calls (reset/load attribs)
	void LoadAttribsFromNotifyCache();
	void ResetNotifyCache();

	FVector GoalLocBlendCompSpace(const FIKRigGoal* Goal, const FTransform& BoneTfm) const;
	
	static int32 FindRootBoneIndex(const FRetargetSkeleton& Skeleton, const int32 PelvisBoneIdx);

#if WITH_EDITOR
	// Debug draw info for source or target pair
	struct FDebugDrawBodyPair
	{
		int32 NodeIdxA;
		int32 NodeIdxB;
	
		FVector PosA_A;
		FVector PosB_B;
	
		FTransform BoneTfmA;
		FTransform BoneTfmB;
	
		bool bFullPos;
		FVector PosB_A;
		FVector PosA_B;

		double Weight;
	};

	struct FDebugBodyTfmInfo
	{
		FVector Center;
		FVector TfmX;
		FVector TfmY;
		FVector TfmZ;
	};

	// Used to hold all debug draw info for convenience
	struct FDebugRelativeIKDrawInfo
	{
		// Source/target vert pair info
		TArray<FDebugConstraintVerts> SourcePairVerts;
		TArray<FDebugConstraintVerts> TargetPairVerts;

		// Body info
		TArray<FDebugDrawBodyInfo> SourceBodyInfo;
		TArray<FDebugDrawBodyInfo> TargetBodyInfo;

		// Body transform vecs
		TArray<FDebugBodyTfmInfo> SourceTfmInfo;
		TArray<FDebugBodyTfmInfo> TargetTfmInfo;

		// Debug info for retarget pairs
		TArray<FDebugConstraintSpace> PairRetargetInfo;
		// Final goal (or post-solve) points with contributions
		TArray<FDebugTargetSolveResult> TargetGoals;
		// Pole vector push spheres (radius, transform)
		TArray<TTuple<float,FTransform>> PoleSphereTfms;
	};

	void DebugDrawBodyCoords(FPrimitiveDrawInterface* InPDI, const FTransform& BaseTransform, double Scale, const TArray<FDebugBodyTfmInfo>& BodyTfms) const;

	void UpdateDebugInfo(
		const FRelativeBodyGraphData& GraphData,
		double SourceScale,
		const FIKRetargetProcessor& Processor,
		const TArray<FTransform>& SourcePose,
		const FPoseOverlay& OutPoseOverlay,
		const TArray<FRelativeConstraintSolveResult>& SolveDeltas,
		const TArray<FDebugConstraintSpace>& PairSpaces);
	void ResetDebugInfo();

	// Collection of all debug structures
	FDebugRelativeIKDrawInfo DebugDrawInfo;

	static UE_API FCriticalSection DebugDataMutex;

	// Mark debug component list as needing init (done in HookupDebugAttachComponents: runs in game thread/AnimGraphPreUpdate)
	void SetupDebugAttachComponents();
	// Attach each DebugAttachComponents entry to pin AttachComponents if there's a match
	void HookupDebugAttachComponents(USkeletalMeshComponent& TargetMeshComponent);
#endif
	
#if WITH_EDITORONLY_DATA
	struct FStrongDebugCompHandle
	{
		FStrongDebugCompHandle() = default;
		FStrongDebugCompHandle(FStrongDebugCompHandle&&) = default;
		FStrongDebugCompHandle& operator=(FStrongDebugCompHandle&&) = default;
		
		// Only valid "copy" of a null instance (def construct tarrays)
		FStrongDebugCompHandle(const FStrongDebugCompHandle&);
		FStrongDebugCompHandle& operator=(const FStrongDebugCompHandle& Other);
		
		~FStrongDebugCompHandle();
		
		TStrongObjectPtr<USkeletalMeshComponent> MeshCompPtr;
	};
	
	// Transient debug preview components
	TArray<FStrongDebugCompHandle> DebugAttachComponents;
	// Set on initialize and cleared after first animgraphpreupdate
	bool bDebugAttachNeedsHookup = false;
#endif // WITH_EDITORONLY_DATA
	
private:
	// TODO: Get rid of this and use volumes for everything
	TObjectPtr<const UPhysicsAsset> TargetPhysicsAsset;

	// TODO: Get rid of all or nearly all cache vars (compute per-frame)
	// Init pose reference so we can get bone delta rotations
	const FResolvedRetargetPose* SourceInitPose = nullptr;
	const FResolvedRetargetPose* TargetInitPose = nullptr;
	TMap<FName, const FResolvedBoneChain*> CacheBoneChains;
	
	// Try to handle input-based root rotation (source-root delta only right now)
	int32 SourceRootBoneIndex = INDEX_NONE;
	// TODO: Should we handle root translation as well?
	FQuat PrevSourceRootRot = FQuat::Identity;
	// Need this in runafterparent (for now)
	FQuat SourceRootRefDelta = FQuat::Identity;

	// Target pelvis bone index, used to translate the whole pelvis subtree for body-floor pushout
	int32 TargetPelvisBoneIndex = INDEX_NONE;
	// Target skeleton bones below the pelvis (pelvis bit clear), moved together with it for body-floor pushout
	TBitArray<> TargetPelvisSubtree;

	// Deepest-penetrating body-floor pushout, computed in Run() (via IntersectPushOut) but applied
	// in RunAfterParent(): OutTargetGlobalPose only reflects the parent IK Rig solve by RunAfterParent
	// time, so writes made to TargetPoseOverlay during Run() never reach it except via IK goals/pins.
	double PendingBodyFloorPushoutMag = 0.0;
	FVector PendingBodyFloorDelta = FVector::ZeroVector;

	// Set when target glue cluster holds a damped prop while PropDampingWithPushOut > 0
	TBitArray<> DampedPropClusterTargets;

	// Static pin bone data (contains data from initialize for applying pin modes)
	TArray<FRelativePinBoneData> PinBoneData;
	
	
	// TODO: Potentially move bUse to frame-only data (pass down if necessary)
	// Are we using baked data
	bool bUseBakedData = false;
	bool bValidBakeData = false;
	// The annotation the source pose last named, see FRelativeBodyAttribDataLoader::LoadAttribData
	FRelativeBodyAnnotationCache AnnotationCache;
	// Baked anim attribute graph/frame data (Loaded from animation annotation)
	FRelativeBodyGraphData BakeGraphData;
	FRelativeBodyFrameData BakeFrameData;
	// Runtime anim attribute graph/frame data (Init/Run computed)
	FRelativeBodyGraphData RuntimeGraphData;
	// Active-only pair data (computed or copied)
	FRelativeBodyFrameData ActiveFrameData;
	TArray<int32> RuntimeNodePairToNodeEdgeMapping;
	// Runtime volume data for sources (node-indexed csrs)
	FRelativeNodeVolumesContainer BaseSourceNodeVolumes;
	// Target volume data (node-indexed csrs) used for intersection bake/runtime built
	FRelativeNodeVolumesContainer BaseTargetNodeVolumes;
	// Indexed by PinBoneData (per-frame pinidx csrs)
	FRelativeNodeVolumesContainer PinNodeVolumes;
	FRelativeNodeVolumesContainer PinIntersectVolumes;
	// Indexed by intersect body
	FRelativeNodeVolumesContainer TargetIntersectVolumes;
	// Per-chain pole vector push data (built on init from PoleVectorSettings body names)
	TArray<UE::PoleVectorIntersect::FPoleVectorChainCache> PoleVectorChainCaches;
	
	// Generalized floor handling
	int32 GraphFloorNodeIndex = INDEX_NONE;
	FQuat FloorOrientComp = FQuat::Identity;
	FVector FloorOffsetComp = FVector::ZeroVector;
	
	// TODO: Potentially put this in "PinContainer" similar to targets
	// Runtime pin components/associated structures
	TArray<int32> SettingsPinIndex;
	// Node-to-pinbone index map to reduce per-frame lookups
	TArray<int32> NodePinIndex;
	// Pin-to-node (per-frame) index map
	TArray<int32> PinNodeFrameIndex;
	// TODO: Move this to source-tfm query once we fixup general IKR
	// HACK: Until we fixup bone-scale handling in IKR track our pin bone scales from SourceMeshComp
	TArray<double> SourcePinScales;
	
	// Semi-generalized handler for mapping/accessing node data
	FNodeSettingsMapping<FIKRetargetRelativeIKOpSettings,EWeightSettings,double> RuntimeWeightMapping = {&GetSettingsWeight};

	// Copy-on-Write target data
	FPoseOverlay TargetPoseOverlay;
	
	// Global (i.e. "Floor" node index, past end of skeletons but positive)
	int32 GlobalIndicatorIndex = INDEX_NONE;
	
	// UID for tracking if anim graph attribs are reset
	uint32 GraphUID = 0;
	// Per-frame Target (ik goal/pin bone) data
	FRelativeNodeTargetContainer NodeTargetContainer;
	// Multi-frame (delta) target data
	TArray<FNodeTargetDeltaData> NodeDeltaData;
	// Multi-frame (delta) edge data
	TArray<FEdgeNodeDeltaData> EdgeNodeDeltaData;
	// Per-frame graph node data (computed at top of ::Run)
	TArray<FNodeTargetFrameData> NodeFrameData;
	// Per-frame edge data
	TArray<FEdgeTargetFrameData> EdgeFrameData;
	// Per-frame bone constraints
	TArray<FSolverNodeConstraint> FrameBoneConstraints;
	
	// Notify data cache when reading notifies (instead of attribs)
	FRelativeIKCacheNotifyData CacheNotifyData;
	
	// Flag to allow OnPlaybackReset/other functions to force delta-data reset
	bool bForceReset = false;
	// Prop Damping usage
	bool bPropDampingInitialized=false;
	// Look for edges in the reset settings property
	bool bResetAnimEdge = false;
};

/* The blueprint/python API for editing a Relative IK Op */
UCLASS(MinimalAPI, BlueprintType)
class UIKRetargetRelativeIKController : public UIKRetargetOpControllerBase
{
	GENERATED_BODY()
	
public:

	/* Get the current op settings as a struct.
	 * @return FIKRetargetRelativeIKOpSettings struct with the current settings used by the op. */
	UFUNCTION(BlueprintCallable, Category = Settings)
	UE_API FIKRetargetRelativeIKOpSettings GetSettings();

	/* Set the solver settings. Input is a custom struct type for this solver.
	 * @param InSettings a FIKRetargetRelativeIKOpSettings struct containing all the settings to apply to this op */
	UFUNCTION(BlueprintCallable, Category = Settings)
	UE_API void SetSettings(FIKRetargetRelativeIKOpSettings InSettings);
};

#undef LOCTEXT_NAMESPACE

#undef UE_API
