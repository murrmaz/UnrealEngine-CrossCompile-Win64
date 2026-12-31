// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_SEQUENCERANIMUSDCODEC_TESTS

#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "Templates/Function.h"
#include "Tests/USDAnimModelTestUtils.h"
#include "UObject/Class.h"
#include "USDAnimCurveAdapter.h"
#include "USDAnimReader.h"
#include "USDAnimRigUtils.h"
#include "USDAnimSchema.h"
#include "USDAnimTypes.h"
#include "USDAnimValidator.h"
#include "USDAnimWriter.h"
#include "USDCurvesConversion.h"
#include "USDCurvesKeys.h"
#include "USDMemory.h"

#if USE_USD_SDK
#include "USDIncludesStart.h"
#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/vec3d.h"
#include "pxr/base/tf/token.h"
#include "pxr/base/ts/knot.h"
#include "pxr/base/ts/knotMap.h"
#include "pxr/base/ts/spline.h"
#include "pxr/base/vt/array.h"
#include "pxr/base/vt/dictionary.h"
#include "pxr/base/vt/value.h"
#include "pxr/usd/sdf/attributeSpec.h"
#include "pxr/usd/sdf/layer.h"
#include "pxr/usd/sdf/path.h"
#include "pxr/usd/sdf/primSpec.h"
#include "pxr/usd/sdf/types.h"
#include "pxr/usd/usd/attribute.h"
#include "pxr/usd/usd/prim.h"
#include "pxr/usd/usd/primDefinition.h"
#include "pxr/usd/usd/primRange.h"
#include "pxr/usd/usd/schemaRegistry.h"
#include "pxr/usd/usd/stage.h"
#include "pxr/usd/usd/timeCode.h"
#include "pxr/usd/usdGeom/xformOp.h"
#include "USDIncludesEnd.h"

#include <string>
#include <vector>
#endif // USE_USD_SDK

namespace UE::SequencerAnimUSD::Tests::CodecTestsPrivate
{
	const FGuid HeroGuid(1, 2, 3, 4);
	const FGuid HeroMeshGuid(5, 6, 7, 8);
	const FGuid SwordGuid(21, 22, 23, 24);
	const FString HeroRig = TEXT("/Game/Rigs/CR_Hero.CR_Hero_C");

	FUSDAnimTarget MakeControlTarget(const FString& ControlName)
	{
		FUSDAnimTarget Target;
		Target.Kind = EUSDAnimTargetKind::Control;
		Target.BindingGuid = HeroMeshGuid;
		Target.ActorLabel = TEXT("Hero");
		Target.ControlRigAsset = HeroRig;
		Target.ControlName = ControlName;
		Target.FileCharacterIndex = 0;
		Target.FileComponentIndex = 1;
		Target.FileTrackIndex = 0;
		return Target;
	}

	FUSDAnimChannel MakeDoubleCurve(const FString& Name, double Offset)
	{
		return MakeCurveChannel(Name, EUSDAnimChannelType::Double, {
			{ 0, Offset, RCIM_Cubic, RCTM_Auto, 0.0005f, 0.0005f },
			{ 8000, Offset + 12.5, RCIM_Linear, RCTM_User },
			{ 16000, Offset - 3.25, RCIM_Cubic, RCTM_SmartAuto, 0.0f, 0.0f } });
	}

	FTransform MakeBakedTransform(int32 Sample, double Offset)
	{
		return FTransform(FQuat(FRotator(10.0 * Sample, 20.0 + Offset, -30.0)), FVector(Offset, 2.0 * Sample, -3.5), FVector(1.0, 1.0 + 0.5 * Sample, 1.0));
	}

	/** Two characters exercising every part of the model, with every value away from its default. */
	FUSDAnimFile MakeTestFile()
	{
		FUSDAnimFile File;

		FUSDAnimHeader& Header = File.Header;
		Header.EngineVersion = TEXT("5.8.0-test");
		Header.EngineChangelist = 60298056;
		Header.Tool = TEXT("SequencerAnimUSD tests");
		Header.DateCreated = FDateTime(2026, 11, 6, 12, 0, 0);
		Header.DateModified = FDateTime(2026, 11, 6, 12, 30, 15);
		Header.User = TEXT("tester");
		Header.Machine = TEXT("test-machine");
		Header.SequencePath = TEXT("/Game/Cinematics/Shot010.Shot010");
		Header.SequenceName = TEXT("Shot010");
		Header.SequenceGuid = FGuid(0x11111111, 0x22222222, 0x33333333, 0x44444444);
		Header.DisplayRate = FFrameRate(30, 1);
		Header.TickResolution = FFrameRate(24000, 1);
		Header.PlaybackStart = -800;
		Header.PlaybackEnd = 96000;
		Header.ExportStart = 0;
		Header.ExportEnd = 16000;
		Header.BakeStartFrame = 0;
		Header.BakeFrameStep = 10;
		Header.BakeFrameCount = 3;

		FUSDAnimLayer& BaseLayer = File.Layers.AddDefaulted_GetRef();
		BaseLayer.Name = TEXT("Base");
		BaseLayer.Index = 0;
		BaseLayer.Type = EUSDAnimLayerType::Base;
		FUSDAnimLayer& JumpLayer = File.Layers.AddDefaulted_GetRef();
		JumpLayer.Name = TEXT("Jump 1");
		JumpLayer.Index = 2;
		JumpLayer.Type = EUSDAnimLayerType::Override;
		JumpLayer.bActive = false;
		JumpLayer.bLocked = true;
		JumpLayer.Weight = 0.5;
		JumpLayer.bKeyed = true;

		File.bHasGlobalTimeWarp = true;
		File.GlobalTimeWarp.Type = EUSDAnimTimeWarpType::TimeWarpCurve;
		File.GlobalTimeWarp.Variant = TEXT("/Script/MovieScene.MovieSceneTimeWarpCurve");
		File.GlobalTimeWarp.Curve = MakeCurveChannel(TEXT("TimeWarp"), EUSDAnimChannelType::Double, {
			{ 0, 0.0, RCIM_Linear, RCTM_User },
			{ 16000, 8000.0, RCIM_Linear, RCTM_User } });
		File.GlobalTimeWarp.PlayRateAnchorMode = EUSDAnimPlayRateAnchorMode::SequencePlaybackStart;

		// Hero: an actor root with Transform and Attach tracks, and a skeletal mesh with a Control Rig
		FUSDAnimCharacter& Hero = File.Characters.AddDefaulted_GetRef();
		Hero.BindingGuid = HeroGuid;
		Hero.BindingName = TEXT("Hero");
		Hero.bSpawnable = true;
		Hero.BindingTags = { TEXT("Main"), TEXT("Hero") };
		Hero.ActorLabel = TEXT("Hero");
		Hero.ActorName = TEXT("BP_Hero_C_1");
		Hero.ActorClassPath = TEXT("/Game/Characters/BP_Hero.BP_Hero_C");

		FUSDAnimComponent& HeroRoot = Hero.Components.AddDefaulted_GetRef();
		HeroRoot.BindingGuid = HeroGuid;
		HeroRoot.Name = TEXT("CollisionCylinder");
		HeroRoot.ClassPath = TEXT("/Script/Engine.CapsuleComponent");
		HeroRoot.Kind = EUSDAnimComponentKind::ActorRoot;
		{
			FUSDAnimTrack& Transform = HeroRoot.Tracks.AddDefaulted_GetRef();
			Transform.Kind = EUSDAnimTrackKind::Transform;
			Transform.DisplayName = TEXT("Transform");
			FUSDAnimSection& Section = Transform.Sections.AddDefaulted_GetRef();
			Section.CompletionMode = EMovieSceneCompletionMode::KeepState;
			Section.bHasStart = true;
			Section.Start = 0;
			Section.bHasEnd = true;
			Section.End = 16000;
			Section.bHasTransformMask = true;
			Section.TransformMask = 0x3FF;
			Section.bQuaternionInterpolation = true;
			Section.bHasWeight = true;
			Section.Weight = MakeCurveChannel(TEXT("Weight"), EUSDAnimChannelType::Float, { { 0, 1.0, RCIM_Cubic, RCTM_Auto } });
			Section.Channels = {
				MakeDoubleCurve(TEXT("Location.X"), 10.0),
				MakeDoubleCurve(TEXT("Location.Y"), -20.0),
				MakeDoubleCurve(TEXT("Location.Z"), 0.0),
				MakeDoubleCurve(TEXT("Rotation.X"), 90.0),
				MakeDoubleCurve(TEXT("Scale.X"), 1.0) };
			Section.Channels[2].bHasDefaultValue = true;
			Section.Channels[2].DefaultValue = 88.0;

			FUSDAnimTrack& Attach = HeroRoot.Tracks.AddDefaulted_GetRef();
			Attach.Kind = EUSDAnimTrackKind::Attach;
			Attach.DisplayName = TEXT("Attach");
			FUSDAnimSection& AttachSection = Attach.Sections.AddDefaulted_GetRef();
			AttachSection.bHasStart = true;
			AttachSection.Start = 4000;
			AttachSection.bHasEnd = true;
			AttachSection.End = 12000;
			AttachSection.Attach.Parent.BindingGuid = SwordGuid;
			AttachSection.Attach.Parent.ActorLabel = TEXT("Sword");
			AttachSection.Attach.Parent.ComponentName = TEXT("StaticMeshComponent0");
			AttachSection.Attach.Parent.SocketName = TEXT("Grip");
			AttachSection.Attach.Parent.FileCharacterIndex = 1;
			AttachSection.Attach.Parent.FileComponentIndex = 0;
			AttachSection.Attach.AttachLocationRule = EUSDAnimAttachRule::KeepWorld;
			AttachSection.Attach.AttachRotationRule = EUSDAnimAttachRule::SnapToTarget;
			AttachSection.Attach.DetachLocationRule = EUSDAnimDetachRule::KeepWorld;
			AttachSection.Attach.DetachScaleRule = EUSDAnimDetachRule::KeepWorld;
		}

		FUSDAnimComponent& HeroMesh = Hero.Components.AddDefaulted_GetRef();
		HeroMesh.BindingGuid = HeroMeshGuid;
		HeroMesh.Name = TEXT("Mesh");
		HeroMesh.ClassPath = TEXT("/Script/Engine.SkeletalMeshComponent");
		HeroMesh.Kind = EUSDAnimComponentKind::SkeletalMesh;
		HeroMesh.SkeletalMeshPath = TEXT("/Game/Characters/SK_Hero.SK_Hero");
		HeroMesh.SkeletonPath = TEXT("/Game/Characters/SK_Hero_Skeleton.SK_Hero_Skeleton");
		{
			FUSDAnimTrack& Rig = HeroMesh.Tracks.AddDefaulted_GetRef();
			Rig.Kind = EUSDAnimTrackKind::ControlRig;
			Rig.DisplayName = TEXT("CR_Hero");
			Rig.bEvalDisabled = true;
			Rig.PriorityOrder = 3;
			Rig.Rig.Asset = HeroRig;
			Rig.Rig.ClassPath = HeroRig;
			Rig.Rig.VariantGuid = FGuid(9, 10, 11, 12);
			Rig.Rig.VariantTags = { TEXT("Deprecated") };
			Rig.Rig.bModular = true;
			Rig.Rig.ControlCount = 6;
			Rig.Rig.ControlsHash = TEXT("0123456789abcdef");

			FUSDAnimSection& Base = Rig.Sections.AddDefaulted_GetRef();
			Base.RowDisplayName = TEXT("Base");
			Base.PreRoll = 800;
			Base.PostRoll = 1600;
			Base.EaseIn = 2400;
			Base.bEaseInManual = true;
			Base.EaseInFunction = TEXT("SineIn");
			Base.EaseOutFunction = TEXT("/Game/Easing/BP_Ease.BP_Ease_C");
			Base.bHasTransformMask = true;
			Base.TransformMask = 0x1FF;
			Base.bHasWeight = true;
			Base.Weight = MakeCurveChannel(TEXT("Weight"), EUSDAnimChannelType::Float, {
				{ 0, 1.0, RCIM_Linear, RCTM_User },
				{ 8000, 0.5, RCIM_Cubic, RCTM_Auto } });
			Base.LayerIndex = 0;
			Base.bHasTimeWarp = true;
			Base.TimeWarp.Type = EUSDAnimTimeWarpType::PlayRateCurve;
			Base.TimeWarp.Variant = TEXT("/Script/MovieScene.MovieScenePlayRateCurve");
			Base.TimeWarp.FixedPlayRate = 1.25;
			Base.TimeWarp.Curve = MakeCurveChannel(TEXT("PlayRate"), EUSDAnimChannelType::Double, {
				{ 0, 1.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f },
				{ 8000, 2.0, RCIM_Cubic, RCTM_Break, 0.0001f, -0.0001f } });
			Base.TimeWarp.PlayRateAnchorMode = EUSDAnimPlayRateAnchorMode::Manual;
			Base.TimeWarp.PlayRateStartFrame = 400;
			Base.TimeWarp.bMuted = true;
			Base.bHasTimecode = true;
			Base.Timecode = FTimecode(1, 2, 3, 4, false);

			FUSDAnimControl& Pelvis = Base.Controls.AddDefaulted_GetRef();
			Pelvis.Name = TEXT("Pelvis");
			Pelvis.ControlType = ERigControlType::EulerTransform;
			Pelvis.ParentName = TEXT("root_ctrl");
			Pelvis.bHasRotationOrderOverride = true;
			Pelvis.RotationOrderOverride = EEulerRotationOrder::ZYX;
			Pelvis.bHasAuthoredRotationOrder = true;
			Pelvis.AuthoredRotationOrder = EEulerRotationOrder::XZY;
			// Channels in non-alphabetical order: Scale before Rotation
			Pelvis.Channels = {
				MakeCurveChannel(TEXT("Pelvis.Location.X"), EUSDAnimChannelType::Float, {
					{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.0f, 0.001f, RCTWM_WeightedLeave, 0.0f, 2.0f },
					{ 8000, 50.0, RCIM_Cubic, RCTM_Break, -0.001f, 0.002f, RCTWM_WeightedBoth, 1.5f, 0.75f },
					{ 16000, 25.5, RCIM_Constant, RCTM_Auto } }),
				MakeCurveChannel(TEXT("Pelvis.Scale.Y"), EUSDAnimChannelType::Float, { { 4000, 1.5, RCIM_Cubic, RCTM_Auto } }),
				MakeCurveChannel(TEXT("Pelvis.Rotation.Z"), EUSDAnimChannelType::Float, {
					{ 0, 45.0, RCIM_Linear, RCTM_User },
					{ 8000, -90.0, RCIM_Cubic, RCTM_SmartAuto } }) };
			Pelvis.Channels[2].PreInfinityExtrap = RCCE_Linear;
			Pelvis.Channels[2].PostInfinityExtrap = RCCE_CycleWithOffset;
			Pelvis.bHasSpaceChannel = true;
			Pelvis.SpaceChannel.bHasDefaultValue = true;
			Pelvis.SpaceChannel.DefaultValue.Type = EUSDAnimSpaceType::World;
			Pelvis.SpaceChannel.Times = { 0, 8000, 12000 };
			Pelvis.SpaceChannel.Values.AddDefaulted();
			FUSDAnimSpace& NullSpace = Pelvis.SpaceChannel.Values.AddDefaulted_GetRef();
			NullSpace.Type = EUSDAnimSpaceType::ControlRig;
			NullSpace.ElementType = TEXT("Null");
			NullSpace.ElementName = TEXT("hips_space");
			Pelvis.SpaceChannel.Values.AddDefaulted_GetRef().Type = EUSDAnimSpaceType::World;

			FUSDAnimControl& Switch = Base.Controls.AddDefaulted_GetRef();
			Switch.Name = TEXT("IK_Switch");
			Switch.ControlType = ERigControlType::Bool;
			Switch.AnimationType = ERigControlAnimationType::AnimationChannel;
			Switch.ParentName = TEXT("Pelvis");
			Switch.Channels = { MakeDiscreteChannel(TEXT("IK_Switch"), EUSDAnimChannelType::Bool, { 0, 4000 }, { 0.0, 1.0 }) };
			Switch.Channels[0].bHasDefaultValue = true;
			Switch.Channels[0].DefaultValue = 1.0;

			FUSDAnimControl& Mode = Base.Controls.AddDefaulted_GetRef();
			Mode.Name = TEXT("Mode");
			Mode.ControlType = ERigControlType::Integer;
			Mode.EnumPath = TEXT("/Script/TestModule.ETestMode");
			Mode.Channels = { MakeDiscreteChannel(TEXT("Mode"), EUSDAnimChannelType::Byte, { 0, 6000 }, { 2.0, 5.0 }) };
			Mode.Channels[0].PreInfinityExtrap = RCCE_Cycle;

			FUSDAnimControl& Count = Base.Controls.AddDefaulted_GetRef();
			Count.Name = TEXT("Count");
			Count.ControlType = ERigControlType::Integer;
			Count.Channels = { MakeDiscreteChannel(TEXT("Count"), EUSDAnimChannelType::Integer, { 0, 2000, 4000 }, { -3.0, 7.0, 100.0 }) };

			FUSDAnimControl& Stick = Base.Controls.AddDefaulted_GetRef();
			Stick.Name = TEXT("Stick");
			Stick.ControlType = ERigControlType::Vector2D;
			Stick.Channels = {
				MakeCurveChannel(TEXT("Stick.X"), EUSDAnimChannelType::Float, { { 0, 0.25, RCIM_Cubic, RCTM_Auto } }),
				MakeCurveChannel(TEXT("Stick.Y"), EUSDAnimChannelType::Float, { { 0, -0.75, RCIM_Cubic, RCTM_Auto } }) };
			Stick.Channels[1].PostInfinityExtrap = RCCE_Oscillate;

			FUSDAnimConstraint& LookAt = Base.Constraints.AddDefaulted_GetRef();
			LookAt.Name = TEXT("LookAtConstraint_1");
			LookAt.ClassPath = TEXT("/Script/Constraints.TickableLookAtConstraint");
			LookAt.Type = EUSDAnimConstraintType::LookAt;
			LookAt.EvaluationOrder = 1;
			LookAt.bMaintainOffset = false;
			LookAt.bDynamicOffset = true;
			LookAt.Weight = 0.75f;
			LookAt.OffsetTranslation = FVector(1.0, 2.0, 3.0);
			LookAt.OffsetRotation = FQuat(0.0, 0.0, 0.6, 0.8);
			LookAt.OffsetScale = FVector(1.0, 2.0, 0.5);
			LookAt.AxisFilter.bY = false;
			LookAt.TranslationFilter.bX = false;
			LookAt.RotationFilter.bZ = false;
			LookAt.ScaleFilter.bX = false;
			LookAt.ScaleFilter.bY = false;
			LookAt.bScaling = true;
			LookAt.LookAtAxis = FVector(0.0, 1.0, 0.0);
			LookAt.Active = MakeDiscreteChannel(TEXT("LookAtConstraint_1"), EUSDAnimChannelType::Bool, { 0, 8000 }, { 1.0, 0.0 });
			LookAt.Active.bHasDefaultValue = true;
			LookAt.Active.DefaultValue = 1.0;
			LookAt.Active.PreInfinityExtrap = RCCE_Cycle;
			LookAt.Active.PostInfinityExtrap = RCCE_Cycle;
			LookAt.Child = MakeControlTarget(TEXT("head_ctrl"));
			LookAt.Parent.BindingGuid = FGuid(77, 78, 79, 80);
			LookAt.Parent.BindingSpace = EUSDAnimBindingSpace::External;
			LookAt.Parent.ActorLabel = TEXT("Camera");
			LookAt.Parent.ComponentName = TEXT("CameraComponent");

			FUSDAnimSection& Jump = Rig.Sections.AddDefaulted_GetRef();
			Jump.RowIndex = 1;
			Jump.RowDisplayName = TEXT("Jump 1");
			Jump.bActive = false;
			Jump.bRowEvalDisabled = true;
			Jump.bLocked = true;
			Jump.BlendType = EMovieSceneBlendType::Override;
			Jump.CompletionMode = EMovieSceneCompletionMode::RestoreState;
			Jump.bHasStart = true;
			Jump.Start = 2000;
			Jump.bHasEnd = true;
			Jump.End = 14000;
			Jump.bHasWeight = true;
			// Linear keys keep tangents that .usda doesn't write
			Jump.Weight = MakeCurveChannel(TEXT("Weight"), EUSDAnimChannelType::Float, {
				{ 2000, 0.0, RCIM_Linear, RCTM_User, 0.0001f, 0.0002f },
				{ 14000, 1.0, RCIM_Linear, RCTM_User, -0.0003f, 0.0004f } });
			Jump.LayerIndex = 1;
			FUSDAnimControl& JumpPelvis = Jump.Controls.AddDefaulted_GetRef();
			JumpPelvis.Name = TEXT("Pelvis");
			JumpPelvis.ControlType = ERigControlType::EulerTransform;
			JumpPelvis.Channels = { MakeCurveChannel(TEXT("Pelvis.Location.Z"), EUSDAnimChannelType::Float, {
				{ 2000, 0.0, RCIM_Cubic, RCTM_Auto },
				{ 8000, 120.0, RCIM_Cubic, RCTM_Auto },
				{ 14000, 0.0, RCIM_Cubic, RCTM_Auto } }) };

			FUSDAnimBakedRig& Baked = HeroMesh.BakedRigs.AddDefaulted_GetRef();
			Baked.TrackIndex = 0;
			for (int32 Sample = 0; Sample < Header.BakeFrameCount; ++Sample)
			{
				Baked.ComponentTransforms.Add(MakeBakedTransform(Sample, -2.0));
			}
			struct FBakedControlSpec
			{
				const TCHAR* Name;
				ERigControlType ControlType;
			};
			const FBakedControlSpec BakedControls[] = {
				{ TEXT("Pelvis"), ERigControlType::EulerTransform },
				{ TEXT("IK_Switch"), ERigControlType::Bool },
				{ TEXT("Mode"), ERigControlType::Integer },
				{ TEXT("Count"), ERigControlType::Integer },
				{ TEXT("Stick"), ERigControlType::Vector2D },
				{ TEXT("Blend"), ERigControlType::Float } };
			for (const FBakedControlSpec& BakedControl : BakedControls)
			{
				FUSDAnimBakedControl& Control = Baked.Controls.AddDefaulted_GetRef();
				Control.Name = BakedControl.Name;
				Control.ControlType = BakedControl.ControlType;
				for (int32 Sample = 0; Sample < Header.BakeFrameCount; ++Sample)
				{
					switch (Control.ControlType)
					{
					case ERigControlType::EulerTransform:
						Control.WorldTransforms.Add(MakeBakedTransform(Sample, 5.0));
						break;
					case ERigControlType::Bool:
						Control.Values.Add(FVector2D(Sample % 2, 0.0));
						break;
					case ERigControlType::Integer:
						Control.Values.Add(FVector2D(Sample * 3 - 1, 0.0));
						break;
					case ERigControlType::Vector2D:
						Control.Values.Add(FVector2D(Sample * 0.5, -0.25 * Sample));
						break;
					default:
						Control.Values.Add(FVector2D(Sample * 0.5, 0.0));
						break;
					}
				}
			}
			Baked.Controls[0].BakeReasons = static_cast<int32>(EUSDAnimBakeReason::Space | EUSDAnimBakeReason::RotationOrder);
			Baked.Controls[4].BakeReasons = static_cast<int32>(EUSDAnimBakeReason::User);
		}

		// Sword: a prop whose Transform track is constrained to Hero's rig
		FUSDAnimCharacter& Sword = File.Characters.AddDefaulted_GetRef();
		Sword.BindingGuid = SwordGuid;
		Sword.BindingName = TEXT("Sword");
		Sword.ActorLabel = TEXT("Sword");
		Sword.ActorName = TEXT("StaticMeshActor_3");
		Sword.ActorClassPath = TEXT("/Script/Engine.StaticMeshActor");

		FUSDAnimComponent& SwordRoot = Sword.Components.AddDefaulted_GetRef();
		SwordRoot.BindingGuid = SwordGuid;
		SwordRoot.Name = TEXT("StaticMeshComponent0");
		SwordRoot.ClassPath = TEXT("/Script/Engine.StaticMeshComponent");
		SwordRoot.Kind = EUSDAnimComponentKind::ActorRoot;
		{
			FUSDAnimTrack& Transform = SwordRoot.Tracks.AddDefaulted_GetRef();
			Transform.Kind = EUSDAnimTrackKind::Transform;
			Transform.DisplayName = TEXT("Transform");
			FUSDAnimSection& Section = Transform.Sections.AddDefaulted_GetRef();
			Section.Channels = { MakeDoubleCurve(TEXT("Location.X"), 1.0), MakeDoubleCurve(TEXT("Rotation.Z"), 0.0) };

			FUSDAnimConstraint& Parent = Section.Constraints.AddDefaulted_GetRef();
			Parent.Name = TEXT("ParentConstraint_1");
			Parent.ClassPath = TEXT("/Script/Constraints.TickableParentConstraint");
			Parent.bDynamicOffset = true;
			Parent.OffsetTranslation = FVector(10.0, -5.0, 2.5);
			Parent.OffsetRotation = FQuat(0.6, 0.0, 0.0, 0.8);
			Parent.Active = MakeDiscreteChannel(TEXT("ParentConstraint_1"), EUSDAnimChannelType::Bool, { 0, 4000, 12000 }, { 1.0, 0.0, 1.0 });
			Parent.Child.BindingGuid = SwordGuid;
			Parent.Child.ActorLabel = TEXT("Sword");
			Parent.Child.ComponentName = TEXT("StaticMeshComponent0");
			Parent.Child.FileCharacterIndex = 1;
			Parent.Child.FileComponentIndex = 0;
			Parent.Parent = MakeControlTarget(TEXT("hand_r_ctrl"));
		}

		return File;
	}

	/** Compares the baked samples within a tolerance, then copies the read ones over the expected ones. */
	void MatchBakedSamples(FAutomationTestBase& Test, FUSDAnimFile& Expected, const FUSDAnimFile& Read)
	{
		for (int32 CharacterIndex = 0; CharacterIndex < FMath::Min(Expected.Characters.Num(), Read.Characters.Num()); ++CharacterIndex)
		{
			FUSDAnimCharacter& ExpectedCharacter = Expected.Characters[CharacterIndex];
			const FUSDAnimCharacter& ReadCharacter = Read.Characters[CharacterIndex];
			for (int32 ComponentIndex = 0; ComponentIndex < FMath::Min(ExpectedCharacter.Components.Num(), ReadCharacter.Components.Num()); ++ComponentIndex)
			{
				TArray<FUSDAnimBakedRig>& ExpectedRigs = ExpectedCharacter.Components[ComponentIndex].BakedRigs;
				const TArray<FUSDAnimBakedRig>& ReadRigs = ReadCharacter.Components[ComponentIndex].BakedRigs;
				for (int32 RigIndex = 0; RigIndex < FMath::Min(ExpectedRigs.Num(), ReadRigs.Num()); ++RigIndex)
				{
					TArray<FTransform>& ExpectedComponent = ExpectedRigs[RigIndex].ComponentTransforms;
					const TArray<FTransform>& ReadComponent = ReadRigs[RigIndex].ComponentTransforms;
					if (Test.TestEqual(TEXT("Baked component transforms"), ReadComponent.Num(), ExpectedComponent.Num()))
					{
						for (int32 Sample = 0; Sample < ReadComponent.Num(); ++Sample)
						{
							Test.TestTrue(*FString::Printf(TEXT("Baked component transform %d"), Sample), ExpectedComponent[Sample].Equals(ReadComponent[Sample], 1e-4));
						}
						ExpectedComponent = ReadComponent;
					}

					for (int32 ControlIndex = 0; ControlIndex < FMath::Min(ExpectedRigs[RigIndex].Controls.Num(), ReadRigs[RigIndex].Controls.Num()); ++ControlIndex)
					{
						FUSDAnimBakedControl& ExpectedControl = ExpectedRigs[RigIndex].Controls[ControlIndex];
						const FUSDAnimBakedControl& ReadControl = ReadRigs[RigIndex].Controls[ControlIndex];
						if (ExpectedControl.WorldTransforms.Num() == ReadControl.WorldTransforms.Num())
						{
							for (int32 Sample = 0; Sample < ReadControl.WorldTransforms.Num(); ++Sample)
							{
								Test.TestTrue(*FString::Printf(TEXT("Baked %s sample %d"), *ReadControl.Name, Sample),
									ExpectedControl.WorldTransforms[Sample].Equals(ReadControl.WorldTransforms[Sample], 1e-4));
							}
							ExpectedControl.WorldTransforms = ReadControl.WorldTransforms;
						}
						if (ExpectedControl.Values.Num() == ReadControl.Values.Num())
						{
							for (int32 Sample = 0; Sample < ReadControl.Values.Num(); ++Sample)
							{
								Test.TestTrue(*FString::Printf(TEXT("Baked %s value %d"), *ReadControl.Name, Sample),
									ExpectedControl.Values[Sample].Equals(ReadControl.Values[Sample], 1e-6));
							}
							ExpectedControl.Values = ReadControl.Values;
						}
					}
				}
			}
		}
	}

	void TestFilesMatch(FAutomationTestBase& Test, const TCHAR* What, const FUSDAnimFile& Written, const FUSDAnimFile& Read)
	{
		const TArray<FString> ExpectedNames = { TEXT("Hero"), TEXT("Sword") };
		Test.TestTrue(*FString::Printf(TEXT("%s: character prim names"), What), Read.Header.CharacterNames == ExpectedNames);

		FUSDAnimFile Expected = Written;
		Expected.Header.CharacterNames = Read.Header.CharacterNames;
		MatchBakedSamples(Test, Expected, Read);
		TestStructsEqual(Test, What, Expected, Read);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDSchemaTest,
	"Plugins.SequencerAnimUSD.Codec.SchemasRegistered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimUSDSchemaTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;

	FString Error;
	if (!TestTrue(TEXT("USD knows the sequencerAnim schemas"), Schema::AreSchemasRegistered(Error)))
	{
		AddError(Error);
		return true;
	}

	FScopedUsdAllocs UsdAllocs;
	const pxr::UsdSchemaRegistry& Registry = pxr::UsdSchemaRegistry::GetInstance();
	for (const char* Name : { Schema::SequenceAPI, Schema::CharacterAPI, Schema::ComponentAPI, Schema::BakedControlsAPI, Schema::BakedControlAPI,
		Schema::TrackAPI, Schema::SectionAPI, Schema::TimeWarpAPI, Schema::ControlAPI, Schema::SpaceSwitchAPI, Schema::TargetAPI,
		Schema::ConstraintAPI, Schema::AttachSectionAPI, Schema::LayerAPI })
	{
		TestNotNull(*FString::Printf(TEXT("%s has a definition"), UTF8_TO_TCHAR(Name)), Registry.FindAppliedAPIPrimDefinition(pxr::TfToken(Name)));
	}

	// Fallbacks of the applied schemas, which the reader uses for properties a file leaves out
	const pxr::UsdStageRefPtr Stage = pxr::UsdStage::CreateInMemory();
	const pxr::UsdPrim Prim = Stage->DefinePrim(pxr::SdfPath("/Section"), pxr::TfToken("Scope"));
	TestTrue(TEXT("SectionAPI applies to a Scope"), Prim.ApplyAPI(pxr::TfToken(Schema::SectionAPI)));
	bool bActive = false;
	TestTrue(TEXT("SectionAPI active has a fallback"), Prim.GetAttribute(pxr::TfToken(Schema::Active)).Get(&bActive));
	TestTrue(TEXT("SectionAPI active falls back to true"), bActive);
	float Weight = 0.0f;
	TestTrue(TEXT("SectionAPI weight has a fallback"), Prim.GetAttribute(pxr::TfToken(Schema::Weight)).Get(&Weight));
	TestEqual(TEXT("SectionAPI weight falls back to 1"), Weight, 1.0f);
	TestTrue(TEXT("TargetAPI applies with the child instance"), Prim.ApplyAPI(pxr::TfToken(Schema::TargetAPI), pxr::TfToken(Schema::ChildInstance)));
	TestTrue(TEXT("The child instance defines sequencerAnim:child:kind"), Prim.GetAttribute(pxr::TfToken("sequencerAnim:child:kind")).IsValid());
#endif // USE_USD_SDK
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDStageRoundTripTest,
	"Plugins.SequencerAnimUSD.Codec.StageRoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimUSDStageRoundTripTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::CodecTestsPrivate;

	const FUSDAnimFile File = MakeTestFile();
	const UE::FUsdStage Stage = CreateExportStage();

	FUSDAnimMessages WriteMessages;
	TestTrue(TEXT("Written to the stage"), WriteToStage(File, Stage, WriteMessages));
	TestNoMessages(*this, TEXT("Write"), WriteMessages);

	FUSDAnimFile Read;
	FUSDAnimMessages ReadMessages;
	TestTrue(TEXT("Read from the stage"), ReadFromStage(Stage, Read, ReadMessages));
	TestNoMessages(*this, TEXT("Read"), ReadMessages);

	TestFilesMatch(*this, TEXT("Stage round trip"), File, Read);
#endif // USE_USD_SDK
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDFileRoundTripTest,
	"Plugins.SequencerAnimUSD.Codec.FileRoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimUSDFileRoundTripTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::CodecTestsPrivate;

	const FUSDAnimFile File = MakeTestFile();
	const FString Directory = FPaths::Combine(FPaths::AutomationTransientDir(), TEXT("SequencerAnimUSD"));
	for (const TCHAR* Extension : { TEXT("usda"), TEXT("usdc") })
	{
		const FString FilePath = FPaths::Combine(Directory, FString::Printf(TEXT("RoundTrip.%s"), Extension));

		FUSDAnimMessages WriteMessages;
		TestTrue(*FString::Printf(TEXT("Wrote %s"), *FilePath), WriteFile(File, FilePath, WriteMessages));
		TestNoMessages(*this, TEXT("Write"), WriteMessages);

		FUSDAnimFile Read;
		FUSDAnimMessages ReadMessages;
		TestTrue(*FString::Printf(TEXT("Read %s"), *FilePath), ReadFile(FilePath, Read, ReadMessages));
		TestNoMessages(*this, TEXT("Read"), ReadMessages);
		TestFilesMatch(*this, *FString::Printf(TEXT(".%s round trip"), Extension), File, Read);

		// The header alone comes from the layer metadata, with the sequence name taken from the sequence path
		FUSDAnimHeader Header;
		FUSDAnimMessages HeaderMessages;
		TestTrue(TEXT("Read the header"), ReadHeader(FilePath, Header, HeaderMessages));
		TestNoMessages(*this, TEXT("Read header"), HeaderMessages);
		FUSDAnimHeader ExpectedHeader = File.Header;
		ExpectedHeader.CharacterNames = Read.Header.CharacterNames;
		TestStructsEqual(*this, *FString::Printf(TEXT(".%s header"), Extension), ExpectedHeader, Header);

		IFileManager::Get().Delete(*FilePath);
	}
#endif // USE_USD_SDK
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDLayerOverFileTest,
	"Plugins.SequencerAnimUSD.Codec.LayerOverFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** Reads a file that another tool saved as a layer over ours, at 24 time codes per second, with that tool's edit to a baked control. */
bool FSequencerAnimUSDLayerOverFileTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::CodecTestsPrivate;

	const FUSDAnimFile File = MakeTestFile();
	const FString Directory = FPaths::Combine(FPaths::AutomationTransientDir(), TEXT("SequencerAnimUSD"));
	const FString FilePath = FPaths::Combine(Directory, TEXT("LayerOverFile.usda"));
	const FString EditPath = FPaths::Combine(Directory, TEXT("LayerOverFileEdit.usda"));
	IFileManager::Get().Delete(*EditPath);
	FUSDAnimMessages WriteMessages;
	if (!TestTrue(TEXT("Wrote the file"), WriteFile(File, FilePath, WriteMessages)))
	{
		return false;
	}

	// The other tool's layer: 24 time codes per second over the file, with the baked pelvis moved up at its middle sample
	const double EditUp = 50.0;
	{
		FScopedUsdAllocs UsdAllocs;
		const pxr::SdfLayerRefPtr EditLayer = pxr::SdfLayer::CreateNew(TCHAR_TO_UTF8(*FPaths::ConvertRelativePathToFull(EditPath)));
		if (!EditLayer)
		{
			AddError(TEXT("Couldn't create the other tool's layer"));
			return false;
		}
		EditLayer->SetTimeCodesPerSecond(24.0);
		EditLayer->SetFramesPerSecond(24.0);
		EditLayer->InsertSubLayerPath(TCHAR_TO_UTF8(*FPaths::GetCleanFilename(FilePath)));
		const pxr::UsdStageRefPtr EditStage = pxr::UsdStage::Open(EditLayer);
		const pxr::UsdAttribute Transform = EditStage->GetPrimAtPath(pxr::SdfPath("/Shot010/Hero/Mesh/Controls/Pelvis"))
			.GetAttribute(pxr::UsdGeomXformOp::GetOpName(pxr::UsdGeomXformOp::TypeTransform));
		std::vector<double> Times;
		if (Transform)
		{
			Transform.GetTimeSamples(&Times);
		}
		if (!TestTrue(TEXT("The layer has the baked pelvis samples at 24 time codes per second"),
			Times.size() == 3 && FMath::IsNearlyEqual(Times[1], 8.0, 1e-9) && FMath::IsNearlyEqual(Times[2], 16.0, 1e-9)))
		{
			return false;
		}
		// Reads every sample before writing any
		std::vector<pxr::GfMatrix4d> Matrices(Times.size(), pxr::GfMatrix4d(1.0));
		for (size_t Index = 0; Index < Times.size(); ++Index)
		{
			Transform.Get(&Matrices[Index], pxr::UsdTimeCode(Times[Index]));
		}
		Matrices[1].SetTranslateOnly(Matrices[1].ExtractTranslation() + pxr::GfVec3d(0.0, 0.0, EditUp));
		for (size_t Index = 0; Index < Times.size(); ++Index)
		{
			Transform.Set(Matrices[Index], pxr::UsdTimeCode(Times[Index]));
		}
		if (!TestTrue(TEXT("Saved the other tool's layer"), EditLayer->Save()))
		{
			return false;
		}
	}

	FUSDAnimFile Read;
	FUSDAnimMessages ReadMessages;
	TestTrue(TEXT("Read the layer over the file"), ReadFile(EditPath, Read, ReadMessages));
	TestNoMessages(*this, TEXT("Read"), ReadMessages);
	FUSDAnimFile Expected = File;
	TArray<FTransform>& PelvisSamples = Expected.Characters[0].Components[1].BakedRigs[0].Controls[0].WorldTransforms;
	if (TestEqual(TEXT("Baked pelvis samples"), PelvisSamples.Num(), 3))
	{
		PelvisSamples[1].AddToTranslation(FVector(0.0, 0.0, EditUp));
	}
	TestFilesMatch(*this, TEXT("Layer over the file"), Expected, Read);

	FUSDAnimHeader Header;
	FUSDAnimMessages HeaderMessages;
	TestTrue(TEXT("Read the header under the layer"), ReadHeader(EditPath, Header, HeaderMessages));
	TestNoMessages(*this, TEXT("Read header"), HeaderMessages);
	FUSDAnimHeader ExpectedHeader = File.Header;
	ExpectedHeader.CharacterNames = Read.Header.CharacterNames;
	TestStructsEqual(*this, TEXT("Header under the layer"), ExpectedHeader, Header);

	FUSDAnimMessages FileValidation;
	FUSDAnimMessages LayerValidation;
	ValidateFile(FilePath, FileValidation);
	ValidateFile(EditPath, LayerValidation);
	TestTrue(TEXT("The layer over the file has the file's validation errors"), LayerValidation.Errors == FileValidation.Errors);
	TestTrue(TEXT("The layer over the file has the file's validation warnings"), LayerValidation.Warnings == FileValidation.Warnings);

	IFileManager::Get().Delete(*EditPath);
	IFileManager::Get().Delete(*FilePath);
#endif // USE_USD_SDK
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDInvalidChannelTest,
	"Plugins.SequencerAnimUSD.Codec.RejectsInconsistentChannels",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimUSDInvalidChannelTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::CodecTestsPrivate;

	FUSDAnimFile File = MakeTestFile();
	FUSDAnimChannel& Channel = File.Characters[0].Components[0].Tracks[0].Sections[0].Channels[0];
	Channel.Values.Pop();

	FUSDAnimMessages Messages;
	TestFalse(TEXT("Writing fails"), WriteToStage(File, CreateExportStage(), Messages));
	TestEqual(TEXT("One error"), Messages.Errors.Num(), 1);
	if (Messages.Errors.Num() == 1)
	{
		TestTrue(TEXT("The error names the channel"), Messages.Errors[0].Contains(Channel.Name));
	}
#endif // USE_USD_SDK
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDValidateTest,
	"Plugins.SequencerAnimUSD.Codec.Validate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Validates the test file, then copies of it with one problem each: errors for what an import would get wrong, warnings for what it
 * ignores or reads with a fallback. Last, reading a file with a validation error fails with that error alone.
 */
bool FSequencerAnimUSDValidateTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::CodecTestsPrivate;

	// The test rig's baked controls are all of its controls, so its track records their hash
	FUSDAnimFile File = MakeTestFile();
	FUSDAnimComponent& HeroMesh = File.Characters[0].Components[1];
	TArray<FString> ControlLines;
	for (const FUSDAnimBakedControl& Control : HeroMesh.BakedRigs[0].Controls)
	{
		ControlLines.Add(Control.Name + TEXT("|") + StaticEnum<ERigControlType>()->GetNameStringByValue(static_cast<int64>(Control.ControlType)));
	}
	HeroMesh.Tracks[0].Rig.ControlsHash = ComputeControlsHash(ControlLines);

	FScopedUsdAllocs UsdAllocs;
	const auto TestFindings = [this](const FString& What, const TArray<FString>& Expected, const TArray<FString>& Actual)
	{
		bool bMatch = Expected.Num() == Actual.Num();
		for (int32 Index = 0; bMatch && Index < Expected.Num(); ++Index)
		{
			bMatch = Actual[Index].Contains(Expected[Index]);
		}
		if (!TestTrue(What, bMatch))
		{
			AddInfo(FString::Printf(TEXT("Expected [%s]; got [%s]"), *FString::Join(Expected, TEXT(" | ")), *FString::Join(Actual, TEXT(" | "))));
		}
	};
	const auto Validate = [this, &TestFindings](const TCHAR* What, const FUSDAnimFile& InFile, TFunctionRef<void(const pxr::UsdStageRefPtr&)> Break,
		const TArray<FString>& ExpectedErrors, const TArray<FString>& ExpectedWarnings)
	{
		const UE::FUsdStage Stage = CreateExportStage();
		FUSDAnimMessages WriteMessages;
		if (!TestTrue(FString::Printf(TEXT("%s: the file is written"), What), WriteToStage(InFile, Stage, WriteMessages)))
		{
			return;
		}
		Break(pxr::UsdStageRefPtr(Stage));
		FUSDAnimMessages Messages;
		ValidateStage(Stage, Messages);
		TestFindings(FString::Printf(TEXT("%s: the errors"), What), ExpectedErrors, Messages.Errors);
		TestFindings(FString::Printf(TEXT("%s: the warnings"), What), ExpectedWarnings, Messages.Warnings);
	};
	const auto Unchanged = [](const pxr::UsdStageRefPtr&)
	{
	};
	const FString RigTrackPath = TEXT("/Shot010/Hero/Sequencer/Mesh/ControlRig_CR_Hero");

	Validate(TEXT("The test file"), File, Unchanged, {}, {});

	Validate(TEXT("Without a header"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		Stage->GetRootLayer()->SetCustomLayerData(pxr::VtDictionary());
	}, { TEXT("no SequencerAnimUSD header") }, {});

	Validate(TEXT("With a character the file doesn't have"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();
		pxr::VtDictionary CustomLayerData = Layer->GetCustomLayerData();
		CustomLayerData.SetValueAtPath(std::string(Schema::HeaderDictionary) + ":" + Schema::HeaderCharacters, pxr::VtValue(pxr::VtArray<std::string>{ "Hero", "Sword", "Ghost" }));
		Layer->SetCustomLayerData(CustomLayerData);
	}, { TEXT("character 'Ghost'") }, {});

	Validate(TEXT("With an empty format version"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();
		pxr::VtDictionary CustomLayerData = Layer->GetCustomLayerData();
		CustomLayerData.SetValueAtPath(std::string(Schema::HeaderDictionary) + ":" + Schema::HeaderFormatVersion, pxr::VtValue(std::string()));
		Layer->SetCustomLayerData(CustomLayerData);
	}, { TEXT("formatVersion is empty") }, {});

	FUSDAnimFile ComponentChild = File;
	ComponentChild.Characters[0].Components[1].Tracks[0].Sections[0].Constraints[0].Child.Kind = EUSDAnimTargetKind::Component;
	Validate(TEXT("With a component child on a Control Rig track"), ComponentChild, Unchanged, { TEXT("child is a Component target") }, { TEXT("child points at") });

	const auto AddSampledChannel = [](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::UsdPrim Section = Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Sword/Sequencer/Sword/Transform/Section0"));
		const pxr::UsdAttribute Channel = Section.CreateAttribute(pxr::TfToken("sequencerAnim:ch:Location:Y"), pxr::SdfValueTypeNames->Double, true);
		Channel.SetCustomDataByKey(pxr::TfToken(UE::USDCurves::Keys::Version), pxr::VtValue(UE::USDCurves::Keys::CurrentVersion));
		Channel.SetCustomDataByKey(pxr::TfToken(UE::USDCurves::Keys::Name), pxr::VtValue(std::string("Location.Y")));
		Channel.Set(1.0, pxr::UsdTimeCode(0.0));
		Channel.Set(2.0, pxr::UsdTimeCode(8000.0));
	};
	Validate(TEXT("With a curve channel the plugin wrote, in time samples"), File, AddSampledChannel, {}, {});

	// The reader reads every character prim when the list is empty, so they are all validated
	Validate(TEXT("With an empty character list"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();
		pxr::VtDictionary CustomLayerData = Layer->GetCustomLayerData();
		CustomLayerData.SetValueAtPath(std::string(Schema::HeaderDictionary) + ":" + Schema::HeaderCharacters, pxr::VtValue(pxr::VtArray<std::string>()));
		Layer->SetCustomLayerData(CustomLayerData);
		pxr::UsdAttribute Channel = Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Sword/Sequencer/Sword/Transform/Section0"))
			.GetAttribute(pxr::TfToken("sequencerAnim:ch:Location:X"));
		pxr::TsSpline Spline = Channel.GetSpline();
		const pxr::TsKnotMap Knots = Spline.GetKnots();
		if (!Knots.empty())
		{
			pxr::TsKnot Knot = *Knots.begin();
			Knot.SetCustomDataByKey(UE::USDCurves::Keys::TangentMode, pxr::VtValue(std::string("Sometimes")));
			Spline.SetKnot(Knot);
			Channel.SetSpline(Spline);
		}
	}, { TEXT("unknown token") }, {});

	const auto FindSwordLocationX = [](const pxr::UsdStageRefPtr& Stage)
	{
		return Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Sword/Sequencer/Sword/Transform/Section0")).GetAttribute(pxr::TfToken("sequencerAnim:ch:Location:X"));
	};
	Validate(TEXT("With an unknown knot tangent mode"), File, [&FindSwordLocationX](const pxr::UsdStageRefPtr& Stage)
	{
		pxr::UsdAttribute Channel = FindSwordLocationX(Stage);
		pxr::TsSpline Spline = Channel.GetSpline();
		const pxr::TsKnotMap Knots = Spline.GetKnots();
		if (!Knots.empty())
		{
			pxr::TsKnot Knot = *Knots.begin();
			Knot.SetCustomDataByKey(UE::USDCurves::Keys::TangentMode, pxr::VtValue(std::string("Sometimes")));
			Spline.SetKnot(Knot);
			Channel.SetSpline(Spline);
		}
	}, { TEXT("unknown token") }, {});
	Validate(TEXT("With a channel without curve:version"), File, [&FindSwordLocationX](const pxr::UsdStageRefPtr& Stage)
	{
		FindSwordLocationX(Stage).ClearCustomDataByKey(pxr::TfToken(UE::USDCurves::Keys::Version));
	}, {}, { TEXT("written by another tool") });
	Validate(TEXT("Without the USDCurves time header"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();
		pxr::VtDictionary CustomLayerData = Layer->GetCustomLayerData();
		CustomLayerData.erase(UE::USDCurves::Keys::Scope);
		Layer->SetCustomLayerData(CustomLayerData);
	}, {}, { TEXT("time header") });

	// Channels another tool wrote or rewrote: no errors, and they read with their keys; without curve keys, with warnings and named after their attributes
	const auto CheckOtherToolChannel = [this, &File, &TestFindings](const TCHAR* What, TFunctionRef<void(const pxr::UsdStageRefPtr&)> Break, const TCHAR* ChannelName,
		int32 ExpectedKeys, bool bHasCurveKeys)
	{
		const UE::FUsdStage Stage = CreateExportStage();
		FUSDAnimMessages WriteMessages;
		if (!TestTrue(FString::Printf(TEXT("%s: the file is written"), What), WriteToStage(File, Stage, WriteMessages)))
		{
			return;
		}
		Break(pxr::UsdStageRefPtr(Stage));
		FUSDAnimMessages Messages;
		ValidateStage(Stage, Messages);
		TestFindings(FString::Printf(TEXT("%s: the errors"), What), {}, Messages.Errors);
		TestFindings(FString::Printf(TEXT("%s: the warnings"), What), bHasCurveKeys ? TArray<FString>()
			: TArray<FString>{ FString::Printf(TEXT("is channel '%s'"), ChannelName), TEXT("no curve:name"), TEXT("written by another tool") }, Messages.Warnings);

		FUSDAnimFile Read;
		FUSDAnimMessages ReadMessages;
		TestTrue(FString::Printf(TEXT("%s: the file reads"), What), ReadFromStage(Stage, Read, ReadMessages));
		int32 NumKeys = INDEX_NONE;
		for (const FUSDAnimCharacter& Character : Read.Characters)
		{
			for (const FUSDAnimComponent& Component : Character.Components)
			{
				for (const FUSDAnimTrack& Track : Component.Tracks)
				{
					for (const FUSDAnimSection& Section : Track.Sections)
					{
						for (const FUSDAnimChannel& Channel : Section.Channels)
						{
							if (Channel.Name == ChannelName)
							{
								NumKeys = Channel.NumKeys();
							}
						}
					}
				}
			}
		}
		TestEqual(FString::Printf(TEXT("%s: the channel reads with its keys"), What), NumKeys, ExpectedKeys);
	};
	CheckOtherToolChannel(TEXT("A spline channel without curve keys"), [&FindSwordLocationX](const pxr::UsdStageRefPtr& Stage)
	{
		FindSwordLocationX(Stage).ClearCustomDataByKey(pxr::TfToken(UE::USDCurves::Keys::Scope));
	}, TEXT("X"), 3, false);
	CheckOtherToolChannel(TEXT("Another tool's channel in time samples"), [](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::UsdAttribute Channel = Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Sword/Sequencer/Sword/Transform/Section0"))
			.CreateAttribute(pxr::TfToken("sequencerAnim:ch:Location:Y"), pxr::SdfValueTypeNames->Double, true);
		Channel.Set(1.0, pxr::UsdTimeCode(0.0));
		Channel.Set(2.0, pxr::UsdTimeCode(8000.0));
	}, TEXT("Y"), 2, false);
	CheckOtherToolChannel(TEXT("A channel the plugin wrote, in time samples"), AddSampledChannel, TEXT("Location.Y"), 2, true);

	// Baked controls another tool wrote as defaults, constant over the bake: no findings, and they read as one transform or value
	const auto MakeBakedDefaults = [](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::UsdAttribute Matrix = Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Hero/Mesh/Controls/Pelvis"))
			.GetAttribute(pxr::UsdGeomXformOp::GetOpName(pxr::UsdGeomXformOp::TypeTransform));
		std::vector<double> Times;
		Matrix.GetTimeSamples(&Times);
		pxr::GfMatrix4d First(1.0);
		if (!Times.empty())
		{
			Matrix.Get(&First, pxr::UsdTimeCode(Times[0]));
		}
		Matrix.Clear();
		Matrix.Set(First, pxr::UsdTimeCode::Default());
		const pxr::UsdAttribute Value = Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Hero/Mesh/Controls/Blend")).GetAttribute(pxr::TfToken(Schema::BakedValue));
		Value.Clear();
		Value.Set(0.5f, pxr::UsdTimeCode::Default());
	};
	Validate(TEXT("With baked controls as defaults"), File, MakeBakedDefaults, {}, {});
	Validate(TEXT("With a blocked time sample on a channel"), File, [&AddSampledChannel](const pxr::UsdStageRefPtr& Stage)
	{
		AddSampledChannel(Stage);
		Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Sword/Sequencer/Sword/Transform/Section0")).GetAttribute(pxr::TfToken("sequencerAnim:ch:Location:Y"))
			.Set(pxr::VtValue(pxr::SdfValueBlock()), pxr::UsdTimeCode(4000.0));
	}, { TEXT("the time sample at 4000 is blocked") }, {});
	Validate(TEXT("With a baked sample between baked frames"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Hero/Mesh/Controls/Blend")).GetAttribute(pxr::TfToken(Schema::BakedValue)).Set(0.25f, pxr::UsdTimeCode(4000.0));
	}, { TEXT("which isn't a baked frame") }, { TEXT("samples for 3 baked frames") });
	Validate(TEXT("With a time header whose second 0 isn't time code 0"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();
		pxr::VtDictionary CustomLayerData = Layer->GetCustomLayerData();
		CustomLayerData.SetValueAtPath(UE::USDCurves::Keys::TimeCodeAtSecondZero, pxr::VtValue(5.0));
		Layer->SetCustomLayerData(CustomLayerData);
	}, {}, { TEXT("timeCodeAtSecondZero 5") });
	{
		const UE::FUsdStage Stage = CreateExportStage();
		FUSDAnimMessages WriteMessages;
		if (TestTrue(TEXT("Baked controls as defaults: the file is written"), WriteToStage(File, Stage, WriteMessages)))
		{
			MakeBakedDefaults(pxr::UsdStageRefPtr(Stage));
			FUSDAnimFile Read;
			FUSDAnimMessages ReadMessages;
			TestTrue(TEXT("Baked controls as defaults: the file reads"), ReadFromStage(Stage, Read, ReadMessages));
			const FUSDAnimBakedControl* Pelvis = nullptr;
			const FUSDAnimBakedControl* Blend = nullptr;
			if (Read.Characters.Num() > 0 && Read.Characters[0].Components.Num() > 1 && Read.Characters[0].Components[1].BakedRigs.Num() > 0)
			{
				for (const FUSDAnimBakedControl& Control : Read.Characters[0].Components[1].BakedRigs[0].Controls)
				{
					if (Control.Name == TEXT("Pelvis"))
					{
						Pelvis = &Control;
					}
					else if (Control.Name == TEXT("Blend"))
					{
						Blend = &Control;
					}
				}
			}
			TestTrue(TEXT("A baked transform written as a default reads as one transform"), Pelvis && Pelvis->WorldTransforms.Num() == 1);
			TestTrue(TEXT("A baked value written as a default reads as one value"), Blend && Blend->Values.Num() == 1 && Blend->Values[0].X == 0.5);
		}
	}

	Validate(TEXT("With a string priority order"), File, [&RigTrackPath](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::SdfPath TrackPath(TCHAR_TO_UTF8(*RigTrackPath));
		const pxr::SdfLayerHandle Layer = Stage->GetRootLayer();
		const pxr::SdfPrimSpecHandle Track = Layer->GetPrimAtPath(TrackPath);
		if (!Track)
		{
			return;
		}
		if (const pxr::SdfAttributeSpecHandle Order = Layer->GetAttributeAtPath(TrackPath.AppendProperty(pxr::TfToken(Schema::PriorityOrder))))
		{
			Track->RemoveProperty(Order);
		}
		if (const pxr::SdfAttributeSpecHandle Order = pxr::SdfAttributeSpec::New(Track, Schema::PriorityOrder, pxr::SdfValueTypeNames->String, pxr::SdfVariabilityUniform))
		{
			Order->SetDefaultValue(pxr::VtValue(std::string("high")));
		}
	}, { TEXT("holds a string value") }, {});

	Validate(TEXT("With an unknown blend type"), File, [&RigTrackPath](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::SdfPath SectionPath(TCHAR_TO_UTF8(*(RigTrackPath + TEXT("/Section1"))));
		Stage->GetPrimAtPath(SectionPath).GetAttribute(pxr::TfToken(Schema::BlendType)).Set(pxr::TfToken("Sideways"));
	}, {}, { TEXT("'Sideways'") });

	Validate(TEXT("With a track outside a component"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		Stage->DefinePrim(pxr::SdfPath("/Shot010/Stray"), pxr::TfToken("Scope")).ApplyAPI(pxr::TfToken(Schema::TrackAPI));
	}, {}, { TEXT("/Shot010/Stray has SequencerAnimTrackAPI") });

	Validate(TEXT("With a space that isn't an element"), File, [&RigTrackPath](const pxr::UsdStageRefPtr& Stage)
	{
		const pxr::SdfPath SpacePath(TCHAR_TO_UTF8(*(RigTrackPath + TEXT("/Section0/Controls/Pelvis/SpaceSwitch"))));
		Stage->GetPrimAtPath(SpacePath).GetAttribute(pxr::TfToken(Schema::Space)).Set(std::string("hips_space"), pxr::UsdTimeCode(8000.0));
	}, {}, { TEXT("space at 8000") });

	Validate(TEXT("With two layers at one index"), File, [](const pxr::UsdStageRefPtr& Stage)
	{
		Stage->GetPrimAtPath(pxr::SdfPath("/Shot010/Sequencer/AnimLayers/Jump_1")).GetAttribute(pxr::TfToken(Schema::LayerIndex)).Set(0);
	}, {}, { TEXT("the same index 0") });

	FUSDAnimFile OtherHash = File;
	OtherHash.Characters[0].Components[1].Tracks[0].Rig.ControlsHash = TEXT("0123456789abcdef");
	Validate(TEXT("With another rig's controls hash"), OtherHash, Unchanged, {}, { TEXT("controlsHash") });

	// A read stops at validation errors, and reports them without the validation warnings
	const FString FilePath = FPaths::Combine(FPaths::AutomationTransientDir(), TEXT("SequencerAnimUSD"), TEXT("Invalid.usda"));
	FUSDAnimMessages WriteMessages;
	if (TestTrue(TEXT("The file with a component child is written"), WriteFile(ComponentChild, FilePath, WriteMessages)))
	{
		FUSDAnimFile Read;
		FUSDAnimMessages ReadMessages;
		TestFalse(TEXT("Reading a file with a validation error fails"), ReadFile(FilePath, Read, ReadMessages));
		TestFindings(TEXT("The read reports the validation error"), { TEXT("child is a Component target") }, ReadMessages.Errors);
		TestTrue(TEXT("The read leaves out the validation warnings"), ReadMessages.Warnings.IsEmpty());
		IFileManager::Get().Delete(*FilePath);
	}
#endif // USE_USD_SDK
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDCurveKeysTest,
	"Plugins.SequencerAnimUSD.Codec.CurveKeys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** The USDCurves keys the writer puts on channels and leaves off the constraints' active channels, its time header, and baked skeletal curves. */
bool FSequencerAnimUSDCurveKeysTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::CodecTestsPrivate;

	const FUSDAnimFile File = MakeTestFile();
	const UE::FUsdStage Stage = CreateExportStage();
	FUSDAnimMessages WriteMessages;
	if (!TestTrue(TEXT("Written to the stage"), WriteToStage(File, Stage, WriteMessages)))
	{
		return true;
	}

	FScopedUsdAllocs UsdAllocs;
	const pxr::UsdStageRefPtr UsdStage(Stage);
	int32 NumChannels = 0;
	int32 NumWithoutCurveKeys = 0;
	int32 NumWithOldKeys = 0;
	int32 NumActive = 0;
	int32 NumActiveWithInfinity = 0;
	int32 NumControlEnums = 0;
	TArray<FString> ChannelEnums;
	for (const pxr::UsdPrim& Prim : UsdStage->Traverse())
	{
		for (const pxr::UsdProperty& Property : Prim.GetAuthoredPropertiesInNamespace(std::string(Schema::ChannelNamespace)))
		{
			const pxr::VtDictionary CustomData = Prim.GetAttribute(Property.GetName()).GetCustomData();
			const pxr::VtValue* Version = CustomData.GetValueAtPath(UE::USDCurves::Keys::Version);
			const pxr::VtValue* Name = CustomData.GetValueAtPath(UE::USDCurves::Keys::Name);
			++NumChannels;
			NumWithoutCurveKeys += (!Version || !Version->IsHolding<int>() || Version->UncheckedGet<int>() != 1 || !Name || !Name->IsHolding<std::string>()) ? 1 : 0;
			NumWithOldKeys += CustomData.find("sequencerAnim") != CustomData.end() ? 1 : 0;
			const pxr::VtValue* Enum = CustomData.GetValueAtPath(UE::USDCurves::Keys::Enum);
			if (Enum && Enum->IsHolding<std::string>())
			{
				ChannelEnums.Add(UTF8_TO_TCHAR(Enum->UncheckedGet<std::string>().c_str()));
			}
		}
		const pxr::UsdAttribute ControlEnum = Prim.GetAttribute(pxr::TfToken("sequencerAnim:enum"));
		NumControlEnums += ControlEnum && ControlEnum.IsAuthored() ? 1 : 0;
		const pxr::UsdAttribute Active = Prim.GetAttribute(pxr::TfToken(Schema::Active));
		if (Active && Active.HasCustomDataKey(pxr::TfToken(UE::USDCurves::Keys::Version)))
		{
			const pxr::VtDictionary CustomData = Active.GetCustomData();
			++NumActive;
			NumActiveWithInfinity += CustomData.GetValueAtPath(UE::USDCurves::Keys::PreInfinity) || CustomData.GetValueAtPath(UE::USDCurves::Keys::PostInfinity) ? 1 : 0;
		}
	}
	TestTrue(TEXT("The file has channels"), NumChannels > 0);
	TestEqual(TEXT("Every channel has curve:version 1 and curve:name"), NumWithoutCurveKeys, 0);
	TestEqual(TEXT("No channel has sequencerAnim custom data"), NumWithOldKeys, 0);
	TestTrue(TEXT("The constraints' active channels are curves"), NumActive >= 2);
	TestEqual(TEXT("No active channel has curve:preInfinity or curve:postInfinity"), NumActiveWithInfinity, 0);
	TestEqual(TEXT("No control prim has sequencerAnim:enum"), NumControlEnums, 0);
	TestTrue(TEXT("Only the enum control's byte channel has curve:enum, with its path"), ChannelEnums == TArray<FString>({ TEXT("/Script/TestModule.ETestMode") }));

	UE::USDCurves::FTimeMapping TimeHeader;
	FString HeaderError;
	const bool bTimeHeader = UE::USDCurves::ReadTimeHeader(UsdStage->GetRootLayer(), TimeHeader, HeaderError);
	const UE::USDCurves::FTimeMapping Expected = MakeTimeMapping(File.Header.TickResolution, File.Header.DisplayRate);
	TestTrue(FString::Printf(TEXT("The time header reads (%s)"), *HeaderError), bTimeHeader);
	TestTrue(TEXT("The time header is the file's time base"), TimeHeader.TimeCodesPerSecond == Expected.TimeCodesPerSecond
		&& TimeHeader.TimeCodeAtSecondZero == Expected.TimeCodeAtSecondZero && TimeHeader.TickResolution == Expected.TickResolution
		&& TimeHeader.DisplayRate == Expected.DisplayRate);

	// Baked skeletal curves keep sequencerAnim:name and have no curve keys
	const UE::FUsdStage CurveStage = CreateExportStage();
	bool bBakedName = false;
	bool bBakedCurveKeys = true;
	{
		const pxr::UsdStageRefPtr CurveUsdStage(CurveStage);
		CurveUsdStage->DefinePrim(pxr::SdfPath("/Anim"), pxr::TfToken("Scope"));
		FBakedCurve Curve;
		Curve.Name = TEXT("jawOpen");
		Curve.Values = { 0.25f, 0.5f };
		FUSDAnimMessages CurveMessages;
		WriteBakedCurves(CurveStage, TEXT("/Anim"), File.Header, { Curve }, CurveMessages);
		for (const pxr::UsdAttribute& Attribute : CurveUsdStage->GetPrimAtPath(pxr::SdfPath("/Anim")).GetAuthoredAttributes())
		{
			const pxr::VtDictionary CustomData = Attribute.GetCustomData();
			const pxr::VtValue* Name = CustomData.GetValueAtPath(Schema::BakedCurveName);
			bBakedName = Name && Name->IsHolding<std::string>() && Name->UncheckedGet<std::string>() == "jawOpen";
			bBakedCurveKeys = CustomData.find(UE::USDCurves::Keys::Scope) != CustomData.end();
		}
	}
	TestTrue(TEXT("A baked skeletal curve keeps sequencerAnim:name"), bBakedName);
	TestFalse(TEXT("A baked skeletal curve has no curve keys"), bBakedCurveKeys);

	// A byte control without an enum path writes no curve:enum, reads back without one, and validates clean
	FUSDAnimFile NoEnum = MakeTestFile();
	FUSDAnimComponent& NoEnumMesh = NoEnum.Characters[0].Components[1];
	TArray<FString> ControlLines;
	for (const FUSDAnimBakedControl& Control : NoEnumMesh.BakedRigs[0].Controls)
	{
		ControlLines.Add(Control.Name + TEXT("|") + StaticEnum<ERigControlType>()->GetNameStringByValue(static_cast<int64>(Control.ControlType)));
	}
	NoEnumMesh.Tracks[0].Rig.ControlsHash = ComputeControlsHash(ControlLines);
	FUSDAnimControl* Mode = NoEnumMesh.Tracks[0].Sections[0].Controls.FindByPredicate([](const FUSDAnimControl& Control)
	{
		return Control.Name == TEXT("Mode");
	});
	TestNotNull(TEXT("The test file has the Mode control"), Mode);
	if (Mode)
	{
		Mode->EnumPath.Reset();
		const UE::FUsdStage NoEnumStage = CreateExportStage();
		FUSDAnimMessages NoEnumMessages;
		TestTrue(TEXT("The file with a byte control without an enum path is written"), WriteToStage(NoEnum, NoEnumStage, NoEnumMessages));
		int32 NumEnums = 0;
		for (const pxr::UsdPrim& Prim : pxr::UsdStageRefPtr(NoEnumStage)->Traverse())
		{
			for (const pxr::UsdProperty& Property : Prim.GetAuthoredPropertiesInNamespace(std::string(Schema::ChannelNamespace)))
			{
				NumEnums += Prim.GetAttribute(Property.GetName()).HasCustomDataKey(pxr::TfToken(UE::USDCurves::Keys::Enum)) ? 1 : 0;
			}
		}
		TestEqual(TEXT("A byte control without an enum path writes no curve:enum"), NumEnums, 0);
		FUSDAnimFile NoEnumRead;
		TestTrue(TEXT("The file with a byte control without an enum path reads"), ReadFromStage(NoEnumStage, NoEnumRead, NoEnumMessages));
		TestFilesMatch(*this, TEXT("A byte control without an enum path"), NoEnum, NoEnumRead);
		FUSDAnimMessages Validation;
		ValidateStage(NoEnumStage, Validation);
		if (!TestTrue(TEXT("A byte control without an enum path validates clean"), Validation.Errors.IsEmpty() && Validation.Warnings.IsEmpty()))
		{
			AddInfo(FString::Join(Validation.Errors, TEXT(" | ")) + TEXT(" || ") + FString::Join(Validation.Warnings, TEXT(" | ")));
		}
	}
#endif // USE_USD_SDK
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_SEQUENCERANIMUSDCODEC_TESTS
