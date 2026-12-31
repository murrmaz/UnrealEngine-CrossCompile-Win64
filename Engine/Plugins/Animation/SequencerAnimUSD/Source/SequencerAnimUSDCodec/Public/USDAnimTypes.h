// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Curves/RealCurve.h"
#include "EulerTransform.h"
#include "Evaluation/Blending/MovieSceneBlendType.h"
#include "Evaluation/MovieSceneCompletionMode.h"
#include "Math/NumericLimits.h"
#include "Math/Quat.h"
#include "Math/Transform.h"
#include "Math/UnrealMathUtility.h"
#include "Math/Vector.h"
#include "Math/Vector2D.h"
#include "Misc/DateTime.h"
#include "Misc/EnumClassFlags.h"
#include "Misc/FrameRate.h"
#include "Misc/Guid.h"
#include "Misc/Timecode.h"
#include "Rigs/RigHierarchyDefines.h"
#include "UObject/ObjectMacros.h"

#include "USDAnimTypes.generated.h"

/**
 * In-memory model of a SequencerAnimUSD file. USDAnimWriter and USDAnimReader map it to the sequencerAnim USD schemas
 * (Resources/UsdResources/Plugins/sequencerAnim), and the exporter and importer map it to Sequencer.
 * Times are ticks at FUSDAnimHeader::TickResolution unless noted otherwise.
 */

namespace UE::SequencerAnimUSD
{
	inline constexpr int32 FormatVersionMajor = 1;
	inline constexpr int32 FormatVersionMinor = 0;
}

UENUM(BlueprintType)
enum class EUSDAnimChannelType : uint8
{
	Float,
	Double,
	Bool,
	Integer,
	Byte
};

UENUM(BlueprintType)
enum class EUSDAnimComponentKind : uint8
{
	/** The tracks are on the actor binding itself. */
	ActorRoot,
	SceneComponent,
	SkeletalMesh
};

UENUM(BlueprintType)
enum class EUSDAnimTrackKind : uint8
{
	ControlRig,
	Transform,
	Attach
};

UENUM(BlueprintType)
enum class EUSDAnimLayerType : uint8
{
	Base,
	Additive,
	Override
};

UENUM(BlueprintType)
enum class EUSDAnimSpaceType : uint8
{
	Parent,
	World,
	/** An element of the same Control Rig, named by FUSDAnimSpace::ElementType and ElementName. */
	ControlRig
};

/** Why import may use a control's baked data instead of its source channels. Bits of FUSDAnimBakedControl::BakeReasons. */
UENUM(BlueprintType, meta = (Bitflags, UseEnumValuesAsMaskValuesInEditor = "true"))
enum class EUSDAnimBakeReason : uint8
{
	None = 0 UMETA(Hidden),
	User = 1 << 0,
	RotationOrder = 1 << 1,
	Space = 1 << 2,
	Constraint = 1 << 3
};
ENUM_CLASS_FLAGS(EUSDAnimBakeReason);

UENUM(BlueprintType)
enum class EUSDAnimTimeWarpType : uint8
{
	FixedPlayRate,
	PlayRateCurve,
	TimeWarpCurve,
	/** A warp that import can't recreate; FUSDAnimTimeWarp::Variant names it. */
	Unsupported
};

/** Mirrors EMovieScenePlayRateCurveAnchorMode. */
UENUM(BlueprintType)
enum class EUSDAnimPlayRateAnchorMode : uint8
{
	SectionRelative,
	SequencePlaybackStart,
	Manual
};

UENUM(BlueprintType)
enum class EUSDAnimTargetKind : uint8
{
	/** An actor or component, optionally with a socket. */
	Component,
	/** A control of a Control Rig track. */
	Control
};

/** Kind of the FMovieSceneObjectBindingID a target came from. */
UENUM(BlueprintType)
enum class EUSDAnimBindingSpace : uint8
{
	Local,
	External,
	Fixed
};

UENUM(BlueprintType)
enum class EUSDAnimConstraintType : uint8
{
	Translation,
	Rotation,
	Scale,
	Parent,
	LookAt
};

/** Mirrors EAttachmentRule. */
UENUM(BlueprintType)
enum class EUSDAnimAttachRule : uint8
{
	KeepRelative,
	KeepWorld,
	SnapToTarget
};

/** Mirrors EDetachmentRule. */
UENUM(BlueprintType)
enum class EUSDAnimDetachRule : uint8
{
	KeepRelative,
	KeepWorld
};

/**
 * One Sequencer channel. Every array holds one entry per key; the interpolation and tangent arrays are only filled for
 * Float and Double channels. Values are doubles whatever the type, which is lossless for float, int32, uint8 and bool.
 */
USTRUCT(BlueprintType)
struct FUSDAnimChannel
{
	GENERATED_BODY()

	/** Sequencer channel name, for example "Location.X" on a Transform section or "Pelvis.Location.X" on a Control Rig section. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Name;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimChannelType Type = EUSDAnimChannelType::Float;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasDefaultValue = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	double DefaultValue = 0.0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TEnumAsByte<ERichCurveExtrapolation> PreInfinityExtrap = RCCE_Constant;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TEnumAsByte<ERichCurveExtrapolation> PostInfinityExtrap = RCCE_Constant;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<int32> Times;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<double> Values;

	/** ERichCurveInterpMode per key. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<uint8> InterpModes;

	/** ERichCurveTangentMode per key. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<uint8> TangentModes;

	/** ERichCurveTangentWeightMode per key. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<uint8> TangentWeightModes;

	/** Value per tick. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<float> ArriveTangents;

	/** Value per tick. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<float> LeaveTangents;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<float> ArriveTangentWeights;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<float> LeaveTangentWeights;

	bool IsCurve() const
	{
		return Type == EUSDAnimChannelType::Float || Type == EUSDAnimChannelType::Double;
	}

	int32 NumKeys() const
	{
		return Times.Num();
	}
};

/** A space-switch value: the control's parent, the world, or an element of the same rig. */
USTRUCT(BlueprintType)
struct FUSDAnimSpace
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimSpaceType Type = EUSDAnimSpaceType::Parent;

	/** ERigElementType name of the space element, for example "Control" or "Null". ControlRig spaces only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ElementType;

	/** ControlRig spaces only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ElementName;
};

/** The space channel of a transform-type control, on the first section of a Control Rig track. */
USTRUCT(BlueprintType)
struct FUSDAnimSpaceChannel
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasDefaultValue = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimSpace DefaultValue;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<int32> Times;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimSpace> Values;
};

/**
 * The child or parent of a constraint, or the parent of an attach section: a component (actor binding, or component
 * binding for a non-root component, plus socket), or a control of a Control Rig track.
 */
USTRUCT(BlueprintType)
struct FUSDAnimTarget
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimTargetKind Kind = EUSDAnimTargetKind::Component;

	/** Binding that resolves the target; for a control, the binding its rig track is on. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FGuid BindingGuid;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimBindingSpace BindingSpace = EUSDAnimBindingSpace::Local;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ActorLabel;

	/** Component targets. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ComponentName;

	/** Component targets. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString SocketName;

	/** Control targets: the rig asset path, as in FUSDAnimRigIdentity::Asset. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ControlRigAsset;

	/** Control targets: as in FUSDAnimRigIdentity::TrackIndex. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 ControlRigTrackIndex = 0;

	/** Control targets. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ControlName;

	/** Index of the target's character in FUSDAnimFile::Characters, or INDEX_NONE when it isn't in the file. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 FileCharacterIndex = INDEX_NONE;

	/** Index of the target's component in that character (its ActorRoot component for the actor binding), or INDEX_NONE when it has none. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 FileComponentIndex = INDEX_NONE;

	/** Control targets: index of the rig track in that component's Tracks, or INDEX_NONE. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 FileTrackIndex = INDEX_NONE;
};

/** X, Y and Z filter of a constraint. */
USTRUCT(BlueprintType)
struct FUSDAnimAxisFilter
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bX = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bY = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bZ = true;
};

/** A constraint channel of a section, with the constraint's properties. Offsets are in Unreal space, as the constraint stores them. */
USTRUCT(BlueprintType)
struct FUSDAnimConstraint
{
	GENERATED_BODY()

	FUSDAnimConstraint()
	{
		Active.Type = EUSDAnimChannelType::Bool;
	}

	/** Object name of the constraint, which Sequencer uses as the channel name. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Name;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ClassPath;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimConstraintType Type = EUSDAnimConstraintType::Parent;

	/** Index in the section's constraint channels. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 Order = 0;

	/** Index in the world's constraint evaluation order at export. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 EvaluationOrder = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bMaintainOffset = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bDynamicOffset = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	float Weight = 1.0f;

	/** Translation and Parent constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FVector OffsetTranslation = FVector::ZeroVector;

	/** Rotation and Parent constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FQuat OffsetRotation = FQuat::Identity;

	/** Scale and Parent constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FVector OffsetScale = FVector::OneVector;

	/** Translation, Rotation and Scale constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimAxisFilter AxisFilter;

	/** Parent constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimAxisFilter TranslationFilter;

	/** Parent constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimAxisFilter RotationFilter;

	/** Parent constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimAxisFilter ScaleFilter;

	/** Parent constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bScaling = false;

	/** LookAt constraints. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FVector LookAtAxis = FVector::XAxisVector;

	/** The active channel: a Bool channel. A default with no keys is an always-active constraint. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimChannel Active;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimTarget Child;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimTarget Parent;
};

/** The parent and rules of an attach section. The child is the section's own binding. */
USTRUCT(BlueprintType)
struct FUSDAnimAttach
{
	GENERATED_BODY()

	/** A Component target on an actor binding. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimTarget Parent;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimAttachRule AttachLocationRule = EUSDAnimAttachRule::KeepRelative;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimAttachRule AttachRotationRule = EUSDAnimAttachRule::KeepRelative;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimAttachRule AttachScaleRule = EUSDAnimAttachRule::KeepRelative;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimDetachRule DetachLocationRule = EUSDAnimDetachRule::KeepRelative;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimDetachRule DetachRotationRule = EUSDAnimDetachRule::KeepRelative;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimDetachRule DetachScaleRule = EUSDAnimDetachRule::KeepRelative;
};

/** A section time warp, or the global (sequence) time warp. */
USTRUCT(BlueprintType)
struct FUSDAnimTimeWarp
{
	GENERATED_BODY()

	FUSDAnimTimeWarp()
	{
		Curve.Type = EUSDAnimChannelType::Double;
	}

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimTimeWarpType Type = EUSDAnimTimeWarpType::FixedPlayRate;

	/** EMovieSceneTimeWarpType name, or the class path of the custom time warp getter. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Variant;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	double FixedPlayRate = 1.0;

	/** Double channel of a curve warp: the play rate (PlayRateCurve) or the warped time in ticks (TimeWarpCurve). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimChannel Curve;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimPlayRateAnchorMode PlayRateAnchorMode = EUSDAnimPlayRateAnchorMode::SectionRelative;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 PlayRateStartFrame = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bMuted = false;

	bool IsCurve() const
	{
		return Type == EUSDAnimTimeWarpType::PlayRateCurve || Type == EUSDAnimTimeWarpType::TimeWarpCurve;
	}
};

/** A control of a Control Rig section, with the channels the section has for it. */
USTRUCT(BlueprintType)
struct FUSDAnimControl
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Name;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	ERigControlType ControlType = ERigControlType::Transform;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	ERigControlAnimationType AnimationType = ERigControlAnimationType::AnimationControl;

	/** Name of the control's parent element. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ParentName;

	/** Enum path of an integer control that uses an enum. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString EnumPath;

	/** True when the track overrides the control's rotation order. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasRotationOrderOverride = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EEulerRotationOrder RotationOrderOverride = EEulerRotationOrder::XYZ;

	/** True when the rig asset authors a rotation order for the control. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasAuthoredRotationOrder = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EEulerRotationOrder AuthoredRotationOrder = EEulerRotationOrder::XYZ;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimChannel> Channels;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasSpaceChannel = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimSpaceChannel SpaceChannel;
};

/** A section of a Control Rig, Transform or Attach track. */
USTRUCT(BlueprintType)
struct FUSDAnimSection
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 RowIndex = 0;

	/** Display name of the track row; layered rows carry the layer name. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString RowDisplayName;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bActive = true;

	/** Saved mute of the section's row, which anim layers use for layer mute. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bRowEvalDisabled = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bLocked = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EMovieSceneBlendType BlendType = EMovieSceneBlendType::Absolute;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EMovieSceneCompletionMode CompletionMode = EMovieSceneCompletionMode::ProjectDefault;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasStart = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 Start = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasEnd = false;

	/** Exclusive. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 End = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 PreRoll = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 PostRoll = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 EaseIn = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 EaseOut = 0;

	/** True when the ease-in duration was set by hand rather than from overlapping sections. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bEaseInManual = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bEaseOutManual = false;

	/** A built-in easing type name, or the class path of a custom easing function. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString EaseInFunction;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString EaseOutFunction;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasTransformMask = false;

	/** EMovieSceneTransformChannel bits. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 TransformMask = 0;

	/** Transform sections. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bQuaternionInterpolation = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasWeight = false;

	/** Float channel. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimChannel Weight;

	/** Index into FUSDAnimFile::Layers, or INDEX_NONE when the section isn't in an exported anim layer. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 LayerIndex = INDEX_NONE;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasTimeWarp = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimTimeWarp TimeWarp;

	/** Set for a section with a start frame whose TimecodeSource isn't the default FTimecode(). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasTimecode = false;

	/** The section's TimecodeSource: the timecode at its start, at the display rate. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FTimecode Timecode;

	/** Control Rig sections: the controls the section has, in channel order. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimControl> Controls;

	/** Transform sections: the Location, Rotation and Scale channels. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimChannel> Channels;

	/** Constraint channels, on the first section of the child's track. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimConstraint> Constraints;

	/** Attach sections. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimAttach Attach;
};

/** Identity of a Control Rig, used to find or create the rig on import and to detect a changed rig. */
USTRUCT(BlueprintType)
struct FUSDAnimRigIdentity
{
	GENERATED_BODY()

	/** Soft object path of the rig: a generated class, a native class or a runtime rig asset. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Asset;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ClassPath;

	/** RigVM variant GUID, shared by every variant of the rig. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FGuid VariantGuid;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FString> VariantTags;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bLayered = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bModular = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bNative = false;

	/** Position among the binding's Control Rig tracks that use the same rig asset. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 TrackIndex = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 ControlCount = 0;

	/** xxHash64, in hex, of the sorted Name|ControlType lines of every control. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ControlsHash;
};

USTRUCT(BlueprintType)
struct FUSDAnimTrack
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimTrackKind Kind = EUSDAnimTrackKind::ControlRig;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString DisplayName;

	/** Saved track mute. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bEvalDisabled = false;

	/** Control Rig tracks. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 PriorityOrder = 0;

	/** Control Rig tracks. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimRigIdentity Rig;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimSection> Sections;
};

/** One baked control: a world transform per baked frame for transform-type controls, a value per frame for the others. */
USTRUCT(BlueprintType)
struct FUSDAnimBakedControl
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Name;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	ERigControlType ControlType = ERigControlType::Transform;

	/** EUSDAnimBakeReason bits. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim", meta = (Bitmask, BitmaskEnum = "/Script/SequencerAnimUSDCodec.EUSDAnimBakeReason"))
	int32 BakeReasons = 0;

	/** Position, Scale, Rotator, Transform, TransformNoScale and EulerTransform controls. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FTransform> WorldTransforms;

	/** The other control types; X holds the value, and Vector2D controls use Y too. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FVector2D> Values;
};

/** The baked controls of one Control Rig track: every control of the rig, including masked controls. */
USTRUCT(BlueprintType)
struct FUSDAnimBakedRig
{
	GENERATED_BODY()

	/** Index of the Control Rig track in the component's Tracks. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 TrackIndex = INDEX_NONE;

	/**
	 * World transform of the component the rig is bound to, per baked frame, or one entry when it doesn't change. A
	 * control's rig-space transform is its world transform times the inverse of this one.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FTransform> ComponentTransforms;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimBakedControl> Controls;

	/** The component transform of a baked sample; identity when there are none. */
	FTransform GetComponentTransform(int32 SampleIndex) const
	{
		if (ComponentTransforms.IsEmpty())
		{
			return FTransform::Identity;
		}
		return ComponentTransforms[FMath::Clamp(SampleIndex, 0, ComponentTransforms.Num() - 1)];
	}
};

/** A component binding of a character, or the actor binding itself (ActorRoot). */
USTRUCT(BlueprintType)
struct FUSDAnimComponent
{
	GENERATED_BODY()

	/** The component binding; the character's binding for ActorRoot. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FGuid BindingGuid;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Name;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ClassPath;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimComponentKind Kind = EUSDAnimComponentKind::ActorRoot;

	/** Skeletal mesh components. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString SkeletalMeshPath;

	/** Skeletal mesh components. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString SkeletonPath;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimTrack> Tracks;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimBakedRig> BakedRigs;

	/**
	 * Baked transform relative to the actor root, per baked frame, or one entry when it doesn't change; empty for the actor
	 * root and when the file has none. Filled by the reader; export bakes it straight into the stage.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FTransform> BakedTransforms;
};

/** One actor binding of the source sequence plus its component bindings. */
USTRUCT(BlueprintType)
struct FUSDAnimCharacter
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FGuid BindingGuid;

	/** Display name of the binding in Sequencer. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString BindingName;

	/** A legacy spawnable or a spawning custom binding. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bSpawnable = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FString> BindingTags;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ActorLabel;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ActorName;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString ActorClassPath;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimComponent> Components;

	/**
	 * Baked world transform of the actor root, per baked frame, or one entry when it doesn't change; empty when the file has
	 * none. Filled by the reader; export bakes it straight into the stage.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FTransform> BakedTransforms;
};

/** An anim layer of the source sequence. */
USTRUCT(BlueprintType)
struct FUSDAnimLayer
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Name;

	/** Stack position in the source sequence; 0 is the Base layer. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 Index = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	EUSDAnimLayerType Type = EUSDAnimLayerType::Additive;

	/** False when the layer is muted. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bActive = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bLocked = false;

	/** Layer weight at export; the sections' weight channels carry the animated weight. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	double Weight = 1.0;

	/** The layer that new keys go to. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bKeyed = false;
};

/** File header, stored in the layer's customLayerData["sequencerAnim"]. */
USTRUCT(BlueprintType)
struct FUSDAnimHeader
{
	GENERATED_BODY()

	/** "<major>.<minor>"; readers reject a newer major version. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString FormatVersion = FString::Printf(TEXT("%d.%d"), UE::SequencerAnimUSD::FormatVersionMajor, UE::SequencerAnimUSD::FormatVersionMinor);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString EngineVersion;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 EngineChangelist = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Tool;

	/** UTC. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FDateTime DateCreated;

	/** UTC. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FDateTime DateModified;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString User;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString Machine;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString SequencePath;

	/** The sequence's name; reading only the header takes it from the object name in SequencePath. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FString SequenceName;

	/** Persistent GUID of the sequence's package. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FGuid SequenceGuid;

	/** Character prim names, in file order. Filled by the reader; the writer names the prims itself. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FString> CharacterNames;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FFrameRate DisplayRate;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FFrameRate TickResolution;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 PlaybackStart = 0;

	/** As recorded in Sequencer. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 PlaybackEnd = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 ExportStart = 0;

	/** Inclusive. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 ExportEnd = 0;

	/** Display-rate frame of the first baked sample. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 BakeStartFrame = 0;

	/** Display-rate frames between baked samples. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 BakeFrameStep = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	int32 BakeFrameCount = 0;

	/** Time, in ticks, of a baked sample. */
	FFrameTime GetBakeTime(int32 SampleIndex) const
	{
		const int64 Frame = static_cast<int64>(BakeStartFrame) + static_cast<int64>(SampleIndex) * BakeFrameStep;
		const int32 ClampedFrame = static_cast<int32>(FMath::Clamp<int64>(Frame, TNumericLimits<int32>::Lowest(), TNumericLimits<int32>::Max()));
		return FFrameRate::TransformTime(FFrameTime(FFrameNumber(ClampedFrame)), DisplayRate, TickResolution);
	}
};

/** Everything in one SequencerAnimUSD file. */
USTRUCT(BlueprintType)
struct FUSDAnimFile
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimHeader Header;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimCharacter> Characters;

	/** Only the layers that hold an exported section. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FUSDAnimLayer> Layers;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	bool bHasGlobalTimeWarp = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	FUSDAnimTimeWarp GlobalTimeWarp;
};

/** Errors, warnings and notes collected while reading, writing, exporting or importing. */
USTRUCT(BlueprintType)
struct FUSDAnimMessages
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FString> Errors;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FString> Warnings;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "USD Anim")
	TArray<FString> Infos;

	bool HasErrors() const
	{
		return !Errors.IsEmpty();
	}
};
