// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Curves/RealCurve.h"
#include "Curves/RichCurve.h"

#define UE_API SEQUENCERANIMUSDCODEC_API

/** Names of the sequencerAnim schemas, prims, properties and custom data keys, as in sequencerAnim/schema.usda. */
namespace UE::SequencerAnimUSD::Schema
{
	// API schemas
	inline constexpr const char* SequenceAPI = "SequencerAnimSequenceAPI";
	inline constexpr const char* CharacterAPI = "SequencerAnimCharacterAPI";
	inline constexpr const char* ComponentAPI = "SequencerAnimComponentAPI";
	inline constexpr const char* BakedControlsAPI = "SequencerAnimBakedControlsAPI";
	inline constexpr const char* BakedControlAPI = "SequencerAnimBakedControlAPI";
	inline constexpr const char* TrackAPI = "SequencerAnimTrackAPI";
	inline constexpr const char* SectionAPI = "SequencerAnimSectionAPI";
	inline constexpr const char* TimeWarpAPI = "SequencerAnimTimeWarpAPI";
	inline constexpr const char* ControlAPI = "SequencerAnimControlAPI";
	inline constexpr const char* SpaceSwitchAPI = "SequencerAnimSpaceSwitchAPI";
	inline constexpr const char* TargetAPI = "SequencerAnimTargetAPI";
	inline constexpr const char* ConstraintAPI = "SequencerAnimConstraintAPI";
	inline constexpr const char* AttachSectionAPI = "SequencerAnimAttachSectionAPI";
	inline constexpr const char* LayerAPI = "SequencerAnimLayerAPI";
	inline constexpr const char* ChildInstance = "child";
	inline constexpr const char* ParentInstance = "parent";

	// Fixed prim names
	inline constexpr const char* SequencerPrim = "Sequencer";
	inline constexpr const char* AnimLayersPrim = "AnimLayers";
	inline constexpr const char* TimeWarpPrim = "TimeWarp";
	inline constexpr const char* ControlsPrim = "Controls";
	inline constexpr const char* ConstraintsPrim = "Constraints";
	inline constexpr const char* SpaceSwitchPrim = "SpaceSwitch";
	inline constexpr const char* SectionPrimPrefix = "Section";
	inline constexpr const char* ControlRigTrackPrimPrefix = "ControlRig_";
	inline constexpr const char* TransformTrackPrim = "Transform";
	inline constexpr const char* AttachTrackPrim = "Attach";
	inline constexpr const char* BakedControlsPrim = "Controls";
	inline constexpr const char* SkeletonPrim = "Skel";
	inline constexpr const char* SkelAnimationPrim = "Anim";

	// SequenceAPI
	inline constexpr const char* SequencePath = "sequencerAnim:sequencePath";
	inline constexpr const char* SequenceName = "sequencerAnim:sequenceName";

	// CharacterAPI
	inline constexpr const char* BindingGuid = "sequencerAnim:binding:guid";
	inline constexpr const char* BindingName = "sequencerAnim:binding:name";
	inline constexpr const char* BindingSpawnable = "sequencerAnim:binding:spawnable";
	inline constexpr const char* BindingTags = "sequencerAnim:binding:tags";
	inline constexpr const char* ActorLabel = "sequencerAnim:actor:label";
	inline constexpr const char* ActorName = "sequencerAnim:actor:name";
	inline constexpr const char* ActorClass = "sequencerAnim:actor:class";

	// Shared by several schemas
	inline constexpr const char* Name = "sequencerAnim:name";
	inline constexpr const char* Class = "sequencerAnim:class";
	inline constexpr const char* Kind = "sequencerAnim:kind";
	inline constexpr const char* Type = "sequencerAnim:type";
	inline constexpr const char* Active = "sequencerAnim:active";
	inline constexpr const char* Locked = "sequencerAnim:locked";
	inline constexpr const char* Weight = "sequencerAnim:weight";
	inline constexpr const char* ControlType = "sequencerAnim:controlType";

	// ComponentAPI
	inline constexpr const char* SkeletalMesh = "sequencerAnim:skeletalMesh";
	inline constexpr const char* Skeleton = "sequencerAnim:skeleton";

	// BakedControlsAPI, BakedControlAPI
	inline constexpr const char* BakedTrack = "sequencerAnim:track";
	inline constexpr const char* BakedComponentTransform = "sequencerAnim:componentTransform";
	inline constexpr const char* BakeReasons = "sequencerAnim:bakeReasons";
	inline constexpr const char* BakedValue = "sequencerAnim:value";

	// Skeletal mesh curves on the SkelAnimation prim
	inline constexpr const char* CurvesPrefix = "sequencerAnim:curves:";

	// TrackAPI
	inline constexpr const char* DisplayName = "sequencerAnim:displayName";
	inline constexpr const char* EvalDisabled = "sequencerAnim:evalDisabled";
	inline constexpr const char* PriorityOrder = "sequencerAnim:priorityOrder";
	inline constexpr const char* RigAsset = "sequencerAnim:controlRig:asset";
	inline constexpr const char* RigClass = "sequencerAnim:controlRig:class";
	inline constexpr const char* RigVariantGuid = "sequencerAnim:controlRig:variantGuid";
	inline constexpr const char* RigVariantTags = "sequencerAnim:controlRig:variantTags";
	inline constexpr const char* RigLayered = "sequencerAnim:controlRig:layered";
	inline constexpr const char* RigModular = "sequencerAnim:controlRig:modular";
	inline constexpr const char* RigNative = "sequencerAnim:controlRig:native";
	inline constexpr const char* RigTrackIndex = "sequencerAnim:controlRig:trackIndex";
	inline constexpr const char* RigControlCount = "sequencerAnim:controlRig:controlCount";
	inline constexpr const char* RigControlsHash = "sequencerAnim:controlRig:controlsHash";

	// SectionAPI
	inline constexpr const char* RowIndex = "sequencerAnim:rowIndex";
	inline constexpr const char* RowDisplayName = "sequencerAnim:rowDisplayName";
	inline constexpr const char* RowEvalDisabled = "sequencerAnim:rowEvalDisabled";
	inline constexpr const char* BlendType = "sequencerAnim:blendType";
	inline constexpr const char* CompletionMode = "sequencerAnim:completionMode";
	inline constexpr const char* RangeStart = "sequencerAnim:range:start";
	inline constexpr const char* RangeEnd = "sequencerAnim:range:end";
	inline constexpr const char* PreRoll = "sequencerAnim:preRoll";
	inline constexpr const char* PostRoll = "sequencerAnim:postRoll";
	inline constexpr const char* EaseIn = "sequencerAnim:easeIn";
	inline constexpr const char* EaseOut = "sequencerAnim:easeOut";
	inline constexpr const char* EaseInManual = "sequencerAnim:easeIn:manual";
	inline constexpr const char* EaseOutManual = "sequencerAnim:easeOut:manual";
	inline constexpr const char* EaseInFunction = "sequencerAnim:easeIn:function";
	inline constexpr const char* EaseOutFunction = "sequencerAnim:easeOut:function";
	inline constexpr const char* TransformMask = "sequencerAnim:transformMask";
	inline constexpr const char* QuaternionInterpolation = "sequencerAnim:quaternionInterpolation";
	inline constexpr const char* Layer = "sequencerAnim:layer";

	// TimeWarpAPI
	inline constexpr const char* Variant = "sequencerAnim:variant";
	inline constexpr const char* FixedPlayRate = "sequencerAnim:fixedPlayRate";
	inline constexpr const char* Curve = "sequencerAnim:curve";
	inline constexpr const char* PlayRateAnchorMode = "sequencerAnim:playRate:anchorMode";
	inline constexpr const char* PlayRateStartFrame = "sequencerAnim:playRate:startFrame";
	inline constexpr const char* Muted = "sequencerAnim:muted";

	// ControlAPI
	inline constexpr const char* AnimationType = "sequencerAnim:animationType";
	inline constexpr const char* Parent = "sequencerAnim:parent";
	inline constexpr const char* RotationOrder = "sequencerAnim:rotationOrder";
	inline constexpr const char* RotationOrderOverride = "sequencerAnim:rotationOrder:override";
	inline constexpr const char* RotationOrderAuthored = "sequencerAnim:rotationOrder:authored";
	inline constexpr const char* DefaultRotationOrder = "Default";
	inline constexpr const char* ChannelNamespace = "sequencerAnim:ch";
	inline constexpr const char* ChannelPrefix = "sequencerAnim:ch:";
	inline constexpr const char* SingleValueChannel = "Value";

	// SpaceSwitchAPI
	inline constexpr const char* Space = "sequencerAnim:space";
	inline constexpr const char* SpaceHasDefault = "sequencerAnim:space:hasDefault";
	inline constexpr const char* ParentSpace = "Parent";
	inline constexpr const char* WorldSpace = "World";

	// TargetAPI properties, after "sequencerAnim:<instance>:"
	inline constexpr const char* TargetKind = "kind";
	inline constexpr const char* TargetBindingGuid = "bindingGuid";
	inline constexpr const char* TargetBindingSpace = "bindingSpace";
	inline constexpr const char* TargetActorLabel = "actorLabel";
	inline constexpr const char* TargetComponent = "component";
	inline constexpr const char* TargetSocket = "socket";
	inline constexpr const char* TargetControlRig = "controlRig";
	inline constexpr const char* TargetControlRigTrackIndex = "controlRigTrackIndex";
	inline constexpr const char* TargetControl = "control";

	// ConstraintAPI
	inline constexpr const char* Order = "sequencerAnim:order";
	inline constexpr const char* EvaluationOrder = "sequencerAnim:evaluationOrder";
	inline constexpr const char* MaintainOffset = "sequencerAnim:maintainOffset";
	inline constexpr const char* DynamicOffset = "sequencerAnim:dynamicOffset";
	inline constexpr const char* OffsetTranslation = "sequencerAnim:offset:translation";
	inline constexpr const char* OffsetRotation = "sequencerAnim:offset:rotation";
	inline constexpr const char* OffsetScale = "sequencerAnim:offset:scale";
	inline constexpr const char* AxisFilter = "sequencerAnim:axisFilter";
	inline constexpr const char* TranslationFilter = "sequencerAnim:filter:translation";
	inline constexpr const char* RotationFilter = "sequencerAnim:filter:rotation";
	inline constexpr const char* ScaleFilter = "sequencerAnim:filter:scale";
	inline constexpr const char* Scaling = "sequencerAnim:scaling";
	inline constexpr const char* LookAtAxis = "sequencerAnim:lookAtAxis";
	inline constexpr const char* ActiveHasDefault = "sequencerAnim:active:hasDefault";
	inline constexpr const char* ActivePreInfinity = "sequencerAnim:active:preInfinity";
	inline constexpr const char* ActivePostInfinity = "sequencerAnim:active:postInfinity";

	// AttachSectionAPI
	inline constexpr const char* AttachLocationRule = "sequencerAnim:attach:locationRule";
	inline constexpr const char* AttachRotationRule = "sequencerAnim:attach:rotationRule";
	inline constexpr const char* AttachScaleRule = "sequencerAnim:attach:scaleRule";
	inline constexpr const char* DetachLocationRule = "sequencerAnim:detach:locationRule";
	inline constexpr const char* DetachRotationRule = "sequencerAnim:detach:rotationRule";
	inline constexpr const char* DetachScaleRule = "sequencerAnim:detach:scaleRule";

	// LayerAPI
	inline constexpr const char* LayerIndex = "sequencerAnim:index";
	inline constexpr const char* LayerKeyed = "sequencerAnim:keyed";

	// Header keys in customLayerData["sequencerAnim"]
	inline constexpr const char* HeaderDictionary = "sequencerAnim";
	inline constexpr const char* HeaderFormatVersion = "formatVersion";
	inline constexpr const char* HeaderEngineVersion = "engineVersion";
	inline constexpr const char* HeaderEngineChangelist = "engineChangelist";
	inline constexpr const char* HeaderTool = "tool";
	inline constexpr const char* HeaderDateCreated = "dateCreated";
	inline constexpr const char* HeaderDateModified = "dateModified";
	inline constexpr const char* HeaderUser = "user";
	inline constexpr const char* HeaderMachine = "machine";
	inline constexpr const char* HeaderSequencePath = "sequencePath";
	inline constexpr const char* HeaderSequenceGuid = "sequenceGuid";
	inline constexpr const char* HeaderCharacters = "characters";
	inline constexpr const char* HeaderDisplayRate = "displayRate";
	inline constexpr const char* HeaderTickResolution = "tickResolution";
	inline constexpr const char* HeaderPlaybackRange = "playbackRange";
	inline constexpr const char* HeaderExportRange = "exportRange";
	inline constexpr const char* HeaderBakeStartFrame = "bakeStartFrame";
	inline constexpr const char* HeaderBakeFrameStep = "bakeFrameStep";
	inline constexpr const char* HeaderBakeFrameCount = "bakeFrameCount";

	/** Custom data key path of a baked skeletal curve's Unreal name. */
	inline constexpr const char* BakedCurveName = "sequencerAnim:name";

	/** Names of ERichCurveExtrapolation values, as in the ConstraintAPI tokens: Cycle, CycleWithOffset, Oscillate, Linear, Constant, None. */
	UE_API const char* ExtrapolationToName(ERichCurveExtrapolation Extrapolation);
	UE_API bool NameToExtrapolation(const char* ValueName, ERichCurveExtrapolation& OutExtrapolation);

	/**
	 * Checks that USD knows the sequencerAnim schemas. This creates the USD schema registry if it doesn't exist yet,
	 * so only call it when a file is read or written, never at startup.
	 */
	UE_API bool AreSchemasRegistered(FString& OutError);

	/** SequencerAnimUSD.ParallelIO: false runs spline building and file reading on one thread. */
	UE_API bool IsParallelIOEnabled();
}

#undef UE_API
