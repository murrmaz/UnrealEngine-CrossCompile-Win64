// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimImporter.h"

#include "Algo/BinarySearch.h"
#include "Animation/Skeleton.h"
#include "Async/ParallelFor.h"
#include "Channels/MovieSceneBoolChannel.h"
#include "Channels/MovieSceneByteChannel.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Channels/MovieSceneIntegerChannel.h"
#include "Channels/MovieSceneTimeWarpChannel.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "ConstraintChannel.h"
#include "ConstraintsManager.h"
#include "Constraints/ControlRigTransformableHandle.h"
#include "ControlRig.h"
#include "ControlRigAssetReference.h"
#include "ControlRigSequencerEditorLibrary.h"
#include "CurveEditorSelection.h"
#include "CurveModel.h"
#include "Engine/SkeletalMesh.h"
#include "EngineUtils.h"
#include "ExtensionLibraries/MovieSceneBindingExtensions.h"
#include "Filters/CurveEditorSmartReduceFilter.h"
#include "GameFramework/Actor.h"
#include "Generators/MovieSceneEasingCurves.h"
#include "Generators/MovieSceneEasingFunction.h"
#include "HAL/IConsoleManager.h"
#include "ISequencer.h"
#include "ISequencerChannelInterface.h"
#include "ISequencerModule.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Modules/ModuleManager.h"
#include "MovieScene.h"
#include "MovieSceneBindingProxy.h"
#include "MovieSceneCommonHelpers.h"
#include "MovieSceneNameableTrack.h"
#include "MovieSceneObjectBindingID.h"
#include "MovieSceneTimeHelpers.h"
#include "Rigs/RigHierarchy.h"
#include "ScopedTransaction.h"
#include "Sections/MovieScene3DAttachSection.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Sections/MovieSceneConstrainedSection.h"
#include "Sequencer/ControlRigSequencerHelpers.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Sequencer/MovieSceneControlRigSpaceChannel.h"
#include "SkeletalMeshEngineData.h"
#include "Templates/Function.h"
#include "Tools/ControlRigWorldPose.h"
#include "Tracks/MovieScene3DAttachTrack.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieSceneTimeWarpTrack.h"
#include "Transform/TransformConstraint.h"
#include "Transform/TransformableHandle.h"
#include "UObject/UnrealType.h"
#include "USDAnimChannelUtils.h"
#include "USDAnimEvaluator.h"
#include "USDAnimExporter.h"
#include "USDAnimReader.h"
#include "USDAnimRigUtils.h"
#include "USDAnimSchema.h"
#include "USDErrorUtils.h"
#include "Variants/MovieScenePlayRateCurve.h"
#include "Variants/MovieSceneTimeWarpCurve.h"
#include "Variants/MovieSceneTimeWarpGetter.h"
#include "Variants/MovieSceneTimeWarpVariant.h"

#define LOCTEXT_NAMESPACE "SequencerAnimUSDImporter"

namespace UE::SequencerAnimUSD
{
	namespace ImporterPrivate
	{
		AActor* GetOwningActor(UObject* Object)
		{
			if (AActor* Actor = Cast<AActor>(Object))
			{
				return Actor;
			}
			const UActorComponent* Component = Cast<UActorComponent>(Object);
			return Component ? Component->GetOwner() : nullptr;
		}

		FString GetActorLabel(UObject* Object)
		{
			const AActor* Actor = GetOwningActor(Object);
			return Actor ? Actor->GetActorLabel() : FString();
		}

		FString GetRigAsset(const UControlRig& ControlRig)
		{
			return ControlRig.GetAssetReference().ToSoftObjectPath().ToString();
		}

		/** Whether the arrays have an element in common. */
		template<typename ElementType>
		bool SharesAny(const TArray<ElementType>& First, const TArray<ElementType>& Second)
		{
			for (const ElementType& Element : First)
			{
				if (Second.Contains(Element))
				{
					return true;
				}
			}
			return false;
		}

		/** The actor's scene component with the name, or its root component when the name is empty. */
		USceneComponent* FindSceneComponent(const AActor* Actor, const FString& Name)
		{
			if (!Actor)
			{
				return nullptr;
			}
			if (Name.IsEmpty())
			{
				return Actor->GetRootComponent();
			}
			for (UActorComponent* Component : Actor->GetComponents())
			{
				if (Component && Component->GetName() == Name)
				{
					return Cast<USceneComponent>(Component);
				}
			}
			return nullptr;
		}

		ETransformConstraintType ToEngineConstraintType(EUSDAnimConstraintType Type)
		{
			switch (Type)
			{
			case EUSDAnimConstraintType::Translation:
				return ETransformConstraintType::Translation;
			case EUSDAnimConstraintType::Rotation:
				return ETransformConstraintType::Rotation;
			case EUSDAnimConstraintType::Scale:
				return ETransformConstraintType::Scale;
			case EUSDAnimConstraintType::LookAt:
				return ETransformConstraintType::LookAt;
			default:
				return ETransformConstraintType::Parent;
			}
		}

		EAttachmentRule ToEngineAttachRule(EUSDAnimAttachRule Rule)
		{
			switch (Rule)
			{
			case EUSDAnimAttachRule::KeepWorld:
				return EAttachmentRule::KeepWorld;
			case EUSDAnimAttachRule::SnapToTarget:
				return EAttachmentRule::SnapToTarget;
			default:
				return EAttachmentRule::KeepRelative;
			}
		}

		EDetachmentRule ToEngineDetachRule(EUSDAnimDetachRule Rule)
		{
			return Rule == EUSDAnimDetachRule::KeepWorld ? EDetachmentRule::KeepWorld : EDetachmentRule::KeepRelative;
		}

		EMovieScenePlayRateCurveAnchorMode ToEngineAnchorMode(EUSDAnimPlayRateAnchorMode Mode)
		{
			switch (Mode)
			{
			case EUSDAnimPlayRateAnchorMode::SequencePlaybackStart:
				return EMovieScenePlayRateCurveAnchorMode::SequencePlaybackStart;
			case EUSDAnimPlayRateAnchorMode::Manual:
				return EMovieScenePlayRateCurveAnchorMode::Manual;
			default:
				return EMovieScenePlayRateCurveAnchorMode::SectionRelative;
			}
		}

		FFilterOptionPerAxis ToEngineAxisFilter(const FUSDAnimAxisFilter& Filter)
		{
			FFilterOptionPerAxis Result;
			Result.bX = Filter.bX;
			Result.bY = Filter.bY;
			Result.bZ = Filter.bZ;
			return Result;
		}

		bool HasRotation(ERigControlType ControlType)
		{
			return ControlType == ERigControlType::Rotator || ControlType == ERigControlType::Transform
				|| ControlType == ERigControlType::TransformNoScale || ControlType == ERigControlType::EulerTransform;
		}

		/** The float channels of a control type that are rotations in degrees, as bits of their index among the control's channels. */
		uint32 GetRotationOffsets(ERigControlType ControlType)
		{
			switch (ControlType)
			{
			case ERigControlType::Rotator:
				return 0x7u;
			case ERigControlType::Transform:
			case ERigControlType::TransformNoScale:
			case ERigControlType::EulerTransform:
				return 0x38u;
			default:
				return 0u;
			}
		}

		/** A rotation order, with no order meaning the plain FRotator order, which is XYZ. */
		EEulerRotationOrder OrderOrDefault(const TOptional<EEulerRotationOrder>& Order)
		{
			return Order.Get(EEulerRotationOrder::XYZ);
		}

		int32 GetHierarchyDepth(const URigHierarchy& Hierarchy, const FRigElementKey& Key)
		{
			int32 Depth = 0;
			FRigElementKey Current = Key;
			// Bounded against a corrupt parent cycle
			while (Depth < 256)
			{
				Current = Hierarchy.GetFirstParent(Current);
				if (!Current.IsValid())
				{
					break;
				}
				++Depth;
			}
			return Depth;
		}

		/** The part of a Sequencer channel name after its control name, for example "Location.X" of "Pelvis.Location.X". */
		FString ChannelSuffix(const FString& ChannelName, const FString& ControlName)
		{
			if (ControlName.IsEmpty())
			{
				return ChannelName;
			}
			if (ChannelName.Equals(ControlName, ESearchCase::IgnoreCase))
			{
				return FString();
			}
			const FString Prefix = ControlName + TEXT(".");
			return ChannelName.StartsWith(Prefix, ESearchCase::IgnoreCase) ? ChannelName.RightChop(Prefix.Len()) : ChannelName;
		}

		/** Old name to new name of the renamed elements of one type, from the hierarchy's previous-name map. */
		TMap<FName, FName> GetRenamedElements(const URigHierarchy& Hierarchy, ERigElementType ElementType)
		{
			TMap<FName, FName> Renamed;
			for (const TPair<FRigHierarchyKey, FRigHierarchyKey>& Pair : Hierarchy.GetPreviousNameMap())
			{
				if (Pair.Key.IsElement() && Pair.Value.IsElement() && Pair.Key.GetElement().Type == ElementType && !Renamed.Contains(Pair.Value.GetElement().Name))
				{
					Renamed.Add(Pair.Value.GetElement().Name, Pair.Key.GetElement().Name);
				}
			}
			return Renamed;
		}

		/** Follows renames from an old element name to one the hierarchy has; NAME_None when there's none. */
		FName FollowRenames(const URigHierarchy& Hierarchy, ERigElementType ElementType, FName Name, const TMap<FName, FName>& Renamed)
		{
			TSet<FName> Visited;
			FName Current = Name;
			while (const FName* Next = Renamed.Find(Current))
			{
				if (Visited.Contains(*Next))
				{
					break;
				}
				Visited.Add(*Next);
				Current = *Next;
				if (Hierarchy.Contains(FRigElementKey(Current, ElementType)))
				{
					return Current;
				}
			}
			return NAME_None;
		}

		/** A built-in easing type or a custom easing class, made for the section; null when the name is empty or unknown. */
		UObject* MakeEasingFunction(UMovieSceneSection& Section, const FString& Name, const TScriptInterface<IMovieSceneEasingFunction>& Current)
		{
			if (Name.IsEmpty())
			{
				return nullptr;
			}
			const int64 BuiltIn = StaticEnum<EMovieSceneBuiltInEasing>()->GetValueByNameString(Name);
			if (BuiltIn != INDEX_NONE)
			{
				UMovieSceneBuiltInEasingFunction* Function = Cast<UMovieSceneBuiltInEasingFunction>(Current.GetObject());
				if (!Function)
				{
					Function = NewObject<UMovieSceneBuiltInEasingFunction>(&Section, NAME_None, RF_Transactional);
				}
				Function->Type = static_cast<EMovieSceneBuiltInEasing>(BuiltIn);
				return Function;
			}
			UClass* Class = FSoftClassPath(Name).TryLoadClass<UObject>();
			if (!Class || !Class->ImplementsInterface(UMovieSceneEasingFunction::StaticClass()))
			{
				return nullptr;
			}
			return NewObject<UObject>(&Section, Class, NAME_None, RF_Transactional);
		}

		/** The space a file space channel has at a time: its last key at or before it, else its first key, else its default. */
		FUSDAnimSpace EvaluateFileSpace(const FUSDAnimSpaceChannel& Channel, int32 Time)
		{
			if (Channel.Times.IsEmpty() || Channel.Values.Num() != Channel.Times.Num())
			{
				return Channel.bHasDefaultValue ? Channel.DefaultValue : FUSDAnimSpace();
			}
			const int32 Index = FMath::Max(0, static_cast<int32>(Algo::UpperBound(Channel.Times, Time)) - 1);
			return Channel.Values[Index];
		}

		FString SpaceKey(const FUSDAnimSpace& Space)
		{
			return Space.ElementType + TEXT("/") + Space.ElementName;
		}

		/** Smart reduces the channels within the range, as Load Animation does with the keys it adds. */
		void SmartReduceChannels(const TSharedRef<ISequencer>& Sequencer, const FSmartReduceParams& Params, UMovieSceneSection& Section, FName ChannelTypeName,
			const TArray<int32>& ChannelIndices, const TRange<FFrameNumber>& Range)
		{
			ISequencerModule& SequencerModule = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"));
			ISequencerChannelInterface* EditorInterface = SequencerModule.FindChannelEditorInterface(ChannelTypeName);
			if (!EditorInterface || !Range.HasLowerBound() || !Range.HasUpperBound())
			{
				return;
			}
			const FFrameRate TickResolution = Sequencer->GetFocusedTickResolution();
			const double MinSeconds = TickResolution.AsSeconds(FFrameTime(Range.GetLowerBoundValue()));
			const double MaxSeconds = TickResolution.AsSeconds(FFrameTime(Range.GetUpperBoundValue()));
			FMovieSceneChannelProxy& Proxy = Section.GetChannelProxy();
			for (const int32 ChannelIndex : ChannelIndices)
			{
				const FMovieSceneChannelHandle Handle = Proxy.MakeHandle(ChannelTypeName, ChannelIndex);
				const UE::Sequencer::FCreateCurveEditorModelParams ModelParams{ &Section, &Section, Sequencer };
				const TUniquePtr<FCurveModel> CurveModel = EditorInterface->CreateCurveEditorModel_Raw(Handle, ModelParams);
				if (!CurveModel)
				{
					continue;
				}
				TArray<FKeyHandle> InRange;
				CurveModel->GetKeys(MinSeconds, MaxSeconds, TNumericLimits<double>::Lowest(), TNumericLimits<double>::Max(), InRange);
				FKeyHandleSet KeySet;
				for (const FKeyHandle& KeyHandle : InRange)
				{
					KeySet.Add(KeyHandle, ECurvePointType::Key);
				}
				FKeyHandleSet ReducedKeys;
				UCurveEditorSmartReduceFilter::SmartReduce(CurveModel.Get(), Params, TOptional<FKeyHandleSet>(KeySet), false, ReducedKeys);
			}
		}

		/** A control of a file Control Rig track and the rig control it goes onto. */
		struct FControlTarget
		{
			/** The rig's control, or NAME_None when it isn't on the rig. */
			FName Name;
			ERigControlType Type = ERigControlType::Transform;
			bool bEnum = false;
			EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;
			FString Detail;

			/** Found through ControlNameMap. */
			bool bMapped = false;

			/** The control's place among its track's file controls, in the order they first appear. */
			int32 FileOrder = INDEX_NONE;

			/** The first file section with the control; its target section takes the baked keys. */
			int32 FirstSectionIndex = INDEX_NONE;
			const FUSDAnimBakedControl* Baked = nullptr;
			bool bUseBaked = false;
			TArray<FString> BakeReasons;

			/** The report entries of the control, one per file section that has it. */
			TArray<int32> EntryIndices;

			/** Relative anchor: the control's keys are rewritten with AnchorLocal, the move in its parent's space (K). */
			bool bAnchorRewrite = false;
			FTransform AnchorLocal;

			/** Relative anchor: the active channels of the constraints that hold the control after the import, the file's (file time) and the target's own (target time). */
			TArray<FMovieSceneConstraintChannel> FileHolds;
			TArray<FMovieSceneConstraintChannel> TargetHolds;

			bool IsImported() const
			{
				return !Name.IsNone() && Status != EUSDAnimMatchStatus::Skipped && Status != EUSDAnimMatchStatus::Missing;
			}
		};

		struct FSectionTarget
		{
			UMovieSceneSection* Section = nullptr;
			bool bCreated = false;

			/** The file section goes into an anim layer the import uses. */
			bool bToLayer = false;

			/** The section is its object's section in an anim layer, which the layer step assigned. */
			bool bLayered = false;

			/** The file section has nothing in the source range, so nothing is created or keyed for it. */
			bool bOutsideSourceRange = false;
			int32 EntryIndex = INDEX_NONE;
		};

		/** A file constraint's active channel, with the Transform channels it keeps in its parent's space as bits 0 to 8. */
		struct FParentSpaceConstraint
		{
			FMovieSceneConstraintChannel Active;
			uint32 Channels = 0;
		};

		struct FTrackTarget
		{
			UMovieSceneTrack* Track = nullptr;
			bool bCreated = false;
			UControlRig* ControlRig = nullptr;
			TMap<FString, FControlTarget> Controls;
			TArray<FSectionTarget> Sections;
			TSet<UMovieSceneSection*> UsedSections;

			/** Transform tracks: what the first section is keyed from when its constraints can't be recreated. */
			const TArray<FTransform>* BakedTransforms = nullptr;
			bool bUseBaked = false;
			int32 EntryIndex = INDEX_NONE;

			/** An actor root's Transform track with Import Relative: the root component's channel values at the import frame. */
			TArray<double> RelativeRootValues;

			/** Import Relative: the constraints of the file track, whose active ranges keep their channels' keys as they are. */
			TArray<FParentSpaceConstraint> ParentSpaceConstraints;

			/** A blending merge can't blend the component and it has no baked transforms, so its existing sections keep their keys. */
			bool bBlendSkipped = false;

			/** Why a blending merge keys the component from baked transforms. */
			FString BlendReason;

			/** Relative anchor: the move of the rig's imported pose in rig space, when the track is relative. */
			TOptional<FTransform> AnchorMove;

			/** Relative anchor: each control's global offset transform at the import frame, before the import. */
			TMap<FName, FTransform> OffsetGlobalsAtStart;

			/** Relative anchor: what the track's report entry says about it. */
			FString AnchorDetail;
		};

		struct FComponentTarget
		{
			FGuid Binding;
			UObject* BoundObject = nullptr;
			TArray<FTrackTarget> Tracks;

			/** Insert puts the binding's Transform keys into an existing section, so its attach sections line up with them (MoveAttachSections). */
			bool bInsertsAttachments = false;

			/** Import Relative: Insert takes the binding off an attach section at the import frame. */
			bool bLeavesAttachAtStart = false;
		};

		struct FCharacterTarget
		{
			FGuid RootBinding;
			AActor* Actor = nullptr;
			TArray<FComponentTarget> Components;

			/** The request chose no binding for the character. */
			bool bLeftOut = false;

			/** Import Relative: the actor root's channel values at the import frame, evaluated before the import changes anything, and its world transform there. */
			TArray<double> RelativeStartValues;
			TArray<double> WorldStartValues;
		};

		/** A file item by its indices: character, component, track, section and an item of the section. */
		struct FFileRef
		{
			int32 Character = INDEX_NONE;
			int32 Component = INDEX_NONE;
			int32 Track = INDEX_NONE;
			int32 Section = INDEX_NONE;
			int32 Item = INDEX_NONE;
		};

		/** A file attach section that waits for every character to be paired, with its entry in the match report. */
		struct FAttachTarget
		{
			FFileRef Ref;
			int32 EntryIndex = INDEX_NONE;

			/** A blending merge keeps the target's attach sections, so this one isn't imported. */
			bool bKept = false;
		};

		/** The target anim layer of a file layer other than Base. */
		struct FLayerTarget
		{
			/** The file layer's name, or "<binding name> <layer name>" when one of its characters goes on another binding. */
			FString Name;
			int32 Index = INDEX_NONE;
			bool bExists = false;
			bool bCreated = false;

			/** Whether a paired character has sections in the layer. */
			bool bImported = false;
			int32 EntryIndex = INDEX_NONE;

			/** The file sections that go into the layer. */
			TArray<FFileRef> Sections;
		};

		/** A track's section to key before the import, and on a Control Rig track each control's. */
		struct FSectionsToKey
		{
			UMovieSceneSection* Section = nullptr;
			TMap<FName, UMovieSceneSection*> ControlSections;
		};

		/** A constraint or attach parent, as the object and attachment the engine paths take. */
		struct FResolvedTarget
		{
			/** A Control Rig or a scene component. */
			UObject* Object = nullptr;
			FName Attachment;
		};

		enum class EKeyTaskType : uint8
		{
			Float,
			Double,
			Bool,
			Byte,
			Integer,
			Constraint,
			Space,
			Shift,
			ShiftFloat,
			ShiftDouble,
			ShiftBool,
			ShiftByte,
			ShiftInteger,
			ShiftSpace
		};

		struct FSpacePlan
		{
			UMovieSceneControlRigParameterSection* Section = nullptr;
			FName ControlName;
			const FUSDAnimSpaceChannel* FileChannel = nullptr;

			/** "<ElementType>/<ElementName>" of the file to the rig element. */
			TMap<FString, FRigElementKey> Elements;
			bool bReplace = false;

			/** The control whose spaces these are, to skip them when it's keyed from baked data. */
			FFileRef Track;
			FString FileControlName;
		};

		struct FKeyTask
		{
			FMovieSceneChannel* Channel = nullptr;
			EKeyTaskType Type = EKeyTaskType::Float;
			const FUSDAnimChannel* FileChannel = nullptr;
			const FSpacePlan* Space = nullptr;
			bool bReplace = false;

			/** The task's entry in the importer's blend channels, for a curve a blending merge blends. */
			int32 BlendIndex = INDEX_NONE;

			/** For a shift of a channel whose key times count from its section's start, the section. */
			const UMovieSceneSection* RelativeSection = nullptr;
		};

		/** A curve a blending merge blends once its range is written: its keys from before the import, and whether it's a rotation in degrees. */
		struct FBlendChannel
		{
			FMovieSceneChannel* Channel = nullptr;
			bool bDouble = false;
			bool bRotation = false;
			FUSDAnimChannel Current;

			/** Replace wrote its range, or its baked keys went in. */
			bool bWritten = false;

			/** Keyed from baked data: left as it was before the import when its baked keys aren't made. */
			bool bBaked = false;
		};

		struct FConstraintPlan
		{
			UMovieSceneSection* Section = nullptr;
			FGuid ConstraintID;
			const FUSDAnimChannel* Active = nullptr;
			bool bReplace = false;

			/** The file constraint, the constraint it goes onto, whether the import made it, and its report entry. */
			FFileRef Ref;
			UTickableTransformConstraint* Constraint = nullptr;
			bool bCreated = false;
			int32 EntryIndex = INDEX_NONE;
		};

		struct FTimeWarpPlan
		{
			UMovieSceneTimeWarpGetter* Getter = nullptr;
			const FUSDAnimTimeWarp* TimeWarp = nullptr;
			UMovieSceneSection* Section = nullptr;

			/** The file time that the time warp's section-relative key times count from. */
			int32 FileOrigin = 0;
		};

		/** A file section whose keys go into a target section. */
		struct FSectionKeysPlan
		{
			FFileRef Ref;
			UMovieSceneSection* Section = nullptr;
			bool bReplace = false;
		};

		/** Channel snapshot that survives a creation path that compensates keys. */
		struct FChannelSnapshot
		{
			FMovieSceneFloatChannel* FloatChannel = nullptr;
			FMovieSceneDoubleChannel* DoubleChannel = nullptr;
			FUSDAnimChannel Data;
		};

		/** A transform control keyed from its baked world transforms into its first section. */
		struct FBakedControl
		{
			UMovieSceneControlRigParameterSection* Section = nullptr;
			const FControlTarget* Target = nullptr;
			FFileRef Ref;
		};

		/** A Transform section keyed from baked transforms. */
		struct FBakedComponent
		{
			UMovieScene3DTransformSection* Section = nullptr;
			const TArray<FTransform>* Transforms = nullptr;

			/** Import Relative: the target's channel values at the import frame, which the first sample's values move to; empty otherwise. */
			TArray<double> RelativeTargetValues;

			/** The file track's first section, whose scale channels give the transforms' scale signs. */
			const FUSDAnimSection* FileSection = nullptr;
		};

		/** A transform as the nine channels of a Transform section: location, rotation (roll, pitch, yaw) and scale. */
		TArray<double> ToTransformChannelValues(const FVector& Location, const FRotator& Rotation, const FVector& Scale)
		{
			return { Location.X, Location.Y, Location.Z, Rotation.Roll, Rotation.Pitch, Rotation.Yaw, Scale.X, Scale.Y, Scale.Z };
		}

		/** The Transform channels a constraint's child keys in the parent's space while it's active, as bits 0 to 8 (location, rotation, scale XYZ); LookAt keys none. */
		uint32 GetParentSpaceChannels(const FUSDAnimConstraint& Constraint)
		{
			const auto Axes = [](const FUSDAnimAxisFilter& Filter, int32 FirstChannel)
			{
				return ((Filter.bX ? 1u : 0u) | (Filter.bY ? 2u : 0u) | (Filter.bZ ? 4u : 0u)) << FirstChannel;
			};
			switch (Constraint.Type)
			{
			case EUSDAnimConstraintType::Translation:
				return Axes(Constraint.AxisFilter, 0);
			case EUSDAnimConstraintType::Rotation:
				return Axes(Constraint.AxisFilter, 3);
			case EUSDAnimConstraintType::Scale:
				return Axes(Constraint.AxisFilter, 6);
			case EUSDAnimConstraintType::Parent:
				return Axes(Constraint.TranslationFilter, 0) | Axes(Constraint.RotationFilter, 3) | (Constraint.bScaling ? Axes(Constraint.ScaleFilter, 6) : 0u);
			default:
				return 0u;
			}
		}

		/** As above, for a constraint of the target sequence. */
		uint32 GetParentSpaceChannels(const UTickableTransformConstraint& Constraint)
		{
			const auto Axes = [](const FFilterOptionPerAxis& Filter, int32 FirstChannel)
			{
				return ((Filter.bX ? 1u : 0u) | (Filter.bY ? 2u : 0u) | (Filter.bZ ? 4u : 0u)) << FirstChannel;
			};
			if (const UTickableTranslationConstraint* Translation = Cast<UTickableTranslationConstraint>(&Constraint))
			{
				return Axes(Translation->AxisFilter, 0);
			}
			if (const UTickableRotationConstraint* Rotation = Cast<UTickableRotationConstraint>(&Constraint))
			{
				return Axes(Rotation->AxisFilter, 3);
			}
			if (const UTickableScaleConstraint* Scale = Cast<UTickableScaleConstraint>(&Constraint))
			{
				return Axes(Scale->AxisFilter, 6);
			}
			if (const UTickableParentConstraint* Parent = Cast<UTickableParentConstraint>(&Constraint))
			{
				return Axes(Parent->TransformFilter.TranslationFilter, 0) | Axes(Parent->TransformFilter.RotationFilter, 3)
					| (Parent->IsScalingEnabled() ? Axes(Parent->TransformFilter.ScaleFilter, 6) : 0u);
			}
			return 0u;
		}

		/** Fills OutCurve with a file curve at the file's tick resolution; false when it has no keys and no default. */
		bool MakeFileCurve(const FUSDAnimChannel& Channel, FFrameRate FileTickResolution, FMovieSceneDoubleChannel& OutCurve)
		{
			if (Channel.Type != EUSDAnimChannelType::Double || (Channel.NumKeys() == 0 && !Channel.bHasDefaultValue))
			{
				return false;
			}
			// Weighted segments evaluate with the channel's tick resolution
			OutCurve.SetTickResolution(FileTickResolution);
			CopyToChannel(Channel, OutCurve);
			return true;
		}

		/** A file curve's value at a time in file ticks; false when it has no keys and no default. */
		bool EvaluateFileCurve(const FUSDAnimChannel& Channel, FFrameRate FileTickResolution, int32 FileTicks, double& OutValue)
		{
			FMovieSceneDoubleChannel Curve;
			return MakeFileCurve(Channel, FileTickResolution, Curve) && Curve.Evaluate(FFrameTime(FileTicks), OutValue);
		}

		/** Whether one of the component's file attach sections evaluates at a time in file ticks: active, and on a track and row that aren't muted. */
		bool IsFileAttachedAt(const FUSDAnimComponent& Component, int32 FileTicks)
		{
			return Component.Tracks.ContainsByPredicate([FileTicks](const FUSDAnimTrack& Track)
			{
				return Track.Kind == EUSDAnimTrackKind::Attach && !Track.bEvalDisabled && Track.Sections.ContainsByPredicate([FileTicks](const FUSDAnimSection& Section)
				{
					return Section.bActive && !Section.bRowEvalDisabled
						&& (!Section.bHasStart || FileTicks >= Section.Start) && (!Section.bHasEnd || FileTicks < Section.End);
				});
			});
		}

		class FImporter
		{
		public:
			FImporter(const FImportRequest& InRequest, const FUSDAnimFile& InFile, FUSDAnimResult& InResult)
				: Request(InRequest)
				, Options(InRequest.Options)
				, File(InFile)
				, Result(InResult)
				, Messages(InResult.Messages)
				, bPreview(InRequest.bPreviewOnly)
			{
			}

			bool Run()
			{
				ULevelSequence* Sequence = Request.Sequence;
				MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;
				if (!Sequence || !MovieScene)
				{
					Messages.Errors.Add(TEXT("Import needs a level sequence."));
					return false;
				}
				if (!bPreview && MovieScene->IsReadOnly())
				{
					Messages.Errors.Add(FString::Printf(TEXT("%s is read-only."), *Sequence->GetPathName()));
					return false;
				}
				Result.Header = File.Header;

				Evaluator = MakeUnique<FSequenceEvaluator>(Request.World, Sequence);
				if (!Evaluator->IsValid())
				{
					Messages.Errors.Add(TEXT("Couldn't create a player to evaluate the sequence."));
					return false;
				}
				Sequencer = Evaluator->GetSequencer();
				bLibrarySequencer = Sequencer.IsValid() && ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer() == Sequencer;
				World = Evaluator->GetWorld();
				if (!SetUpTimes())
				{
					return false;
				}

				TOptional<FScopedTransaction> Transaction;
				if (!bPreview)
				{
					Transaction.Emplace(LOCTEXT("ImportUSDAnim", "Import USD Animation"));
					MovieScene->Modify();
				}

				if (!PairFileCharacters())
				{
					if (Transaction.IsSet())
					{
						Transaction->Cancel();
					}
					return false;
				}
				CaptureRelativeStarts();
				PlanAnimLayers();
				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					ImportCharacter(CharacterIndex);
				}
				NoteUnusedMapEntries();
				// Sections outside anim layers, then the layers, then the sections that go into them
				ImportSections(false);
				ImportAnimLayers();
				ImportSections(true);
				KeepTargetAttachments();
				ImportConstraints();
				ImportAttachments();
				ImportGlobalTimeWarp();
				FinalizeControls();
				if (bPreview)
				{
					return !Messages.HasErrors();
				}

				ApplySectionRanges();
				ReconstructSections();
				CopyKeys();
				CopyTimeWarpKeys();
				MarkWrittenSectionsChanged();
				// The transient player goes before the baked keys evaluate the sequence through Sequencer. DestroyActor records it in the
				// import's transaction, as it does for any editor actor
				Evaluator.Reset();
				ApplyBakedFallbacks();
				BlendWrittenChannels();
				Finish();
				return !Messages.HasErrors();
			}

		private:
			/** Replace or Additive: the import writes over [T, T + D) and moves nothing. */
			bool IsRangeMerge() const
			{
				return Options.Merge != EUSDAnimImportMerge::Insert;
			}

			/** Additive, or Replace at a weight other than 1: existing target sections are blended after the key pass. */
			bool IsBlendingMerge() const
			{
				return Options.Merge == EUSDAnimImportMerge::Additive || (Options.Merge == EUSDAnimImportMerge::Replace && Options.MergeWeight != 1.0f);
			}

			void Warn(const FString& Message)
			{
				Messages.Warnings.Add(Message);
			}

			int32 AddEntry(int32 Depth, const FString& Label, EUSDAnimMatchStatus Status, const FString& Detail = FString())
			{
				FUSDAnimMatchEntry& Entry = Result.Match.Entries.AddDefaulted_GetRef();
				Entry.Depth = Depth;
				Entry.Label = Label;
				Entry.Status = Status;
				Entry.Detail = Detail;
				return Result.Match.Entries.Num() - 1;
			}

			UObject* FindFirstBoundObject(const FGuid& BindingGuid) const
			{
				if (!Evaluator.IsValid() || !BindingGuid.IsValid())
				{
					return nullptr;
				}
				const TArray<UObject*> Objects = Evaluator->FindBoundObjects(BindingGuid);
				return Objects.IsEmpty() ? nullptr : Objects[0];
			}

			int32 ToTargetDuration(int32 FileTicks) const
			{
				return Times.ToTargetDuration(FileTicks).Value;
			}

			/** The import frame, the frames that import and Fit's scale; false after adding an error. */
			bool SetUpTimes()
			{
				const FFrameRate TargetResolution = MovieScene->GetTickResolution();
				const FFrameRate TargetDisplayRate = MovieScene->GetDisplayRate();
				const auto ToTargetTicks = [TargetDisplayRate, TargetResolution](FFrameNumber Frame)
				{
					return FFrameRate::TransformTime(FFrameTime(Frame), TargetDisplayRate, TargetResolution).RoundToFrame();
				};
				const auto ToTargetFrame = [TargetDisplayRate, TargetResolution](FFrameNumber Ticks)
				{
					return FFrameRate::TransformTime(FFrameTime(Ticks), TargetResolution, TargetDisplayRate).RoundToFrame().Value;
				};
				FFrameNumber Start = ToTargetTicks(Options.SpecifiedFrame);
				FFrameNumber FitEnd = ToTargetTicks(Options.FitEndFrame);
				const TCHAR* StartName = TEXT("the specified frame");
				if (Options.ImportTime == EUSDAnimImportTime::CurrentFrame)
				{
					if (Sequencer.IsValid())
					{
						Start = Sequencer->GetLocalTime().ConvertTo(TargetResolution).FloorToFrame();
						StartName = TEXT("the current frame");
					}
					else
					{
						Messages.Infos.Add(TEXT("No Sequencer is open on the sequence, so the import starts at the specified frame instead of the current one."));
					}
				}
				else if (Options.ImportTime == EUSDAnimImportTime::SelectionRange)
				{
					const TRange<FFrameNumber> Selection = MovieScene->GetSelectionRange();
					if (!Selection.IsEmpty() && Selection.HasLowerBound() && Selection.HasUpperBound())
					{
						Start = UE::MovieScene::DiscreteInclusiveLower(Selection);
						// The last frame that starts before the range's exclusive end
						FitEnd = ToTargetTicks(FFrameRate::TransformTime(FFrameTime(UE::MovieScene::DiscreteExclusiveUpper(Selection)), TargetResolution, TargetDisplayRate).CeilToFrame() - 1);
						StartName = TEXT("the selection range's start");
					}
					else
					{
						Messages.Infos.Add(TEXT("No selection range is set, so the import starts at the specified frame."));
					}
				}

				const FUSDAnimHeader& Header = File.Header;
				const auto ToFileFrame = [&Header](int32 FileTicks)
				{
					return FFrameRate::TransformTime(FFrameTime(FileTicks), Header.TickResolution, Header.DisplayRate).RoundToFrame();
				};
				int32 SourceStart = Header.ExportStart;
				int32 SourceEnd = Header.ExportEnd;
				if (Options.bUseSourceRange)
				{
					if (Options.SourceStartFrame > Options.SourceEndFrame)
					{
						Messages.Errors.Add(FString::Printf(TEXT("The source range starts at frame %d, after its end at frame %d."), Options.SourceStartFrame.Value, Options.SourceEndFrame.Value));
						return false;
					}
					const FFrameNumber ExportStartFrame = ToFileFrame(Header.ExportStart);
					const FFrameNumber ExportEndFrame = ToFileFrame(Header.ExportEnd);
					const FFrameNumber FirstFrame = FMath::Clamp(Options.SourceStartFrame, ExportStartFrame, ExportEndFrame);
					const FFrameNumber LastFrame = FMath::Clamp(Options.SourceEndFrame, ExportStartFrame, ExportEndFrame);
					if (FirstFrame != Options.SourceStartFrame || LastFrame != Options.SourceEndFrame)
					{
						Warn(FString::Printf(TEXT("The source range, frames %d to %d, is clamped to the file's export range, frames %d to %d"),
							Options.SourceStartFrame.Value, Options.SourceEndFrame.Value, ExportStartFrame.Value, ExportEndFrame.Value));
					}
					// A range end on the export range's first or last frame takes that end's own tick
					SourceStart = FirstFrame == ExportStartFrame ? Header.ExportStart
						: FFrameRate::TransformTime(FFrameTime(FirstFrame), Header.DisplayRate, Header.TickResolution).RoundToFrame().Value;
					SourceEnd = LastFrame == ExportEndFrame ? Header.ExportEnd
						: FFrameRate::TransformTime(FFrameTime(LastFrame), Header.DisplayRate, Header.TickResolution).RoundToFrame().Value;
				}

				if (Options.bFitToRange)
				{
					if (SourceEnd <= SourceStart)
					{
						Messages.Errors.Add(TEXT("Fit needs a source range of more than one frame."));
						return false;
					}
					if (FitEnd <= Start)
					{
						Messages.Errors.Add(FString::Printf(TEXT("The fit end frame %d isn't after the import frame %d."), ToTargetFrame(FitEnd), ToTargetFrame(Start)));
						return false;
					}
					Times = FImportTimes::MakeFitted(Header.TickResolution, Header.DisplayRate, SourceStart, SourceEnd, TargetResolution, TargetDisplayRate, Start, FitEnd);
				}
				else
				{
					Times = FImportTimes::Make(Header.TickResolution, Header.DisplayRate, SourceStart, SourceEnd, TargetResolution, TargetDisplayRate, Start);
				}
				Times.bClipToRange = SourceStart > Header.ExportStart || SourceEnd < Header.ExportEnd;

				FString Info = FString::Printf(TEXT("The file's frame %d (%s) goes to frame %d, %s."), ToFileFrame(SourceStart).Value,
					Options.bUseSourceRange ? TEXT("its source range start") : TEXT("its export start"), ToTargetFrame(Start), StartName);
				if (Times.Scale != 1.0)
				{
					Info += FString::Printf(TEXT(" Fit scales it by %.3f, so file frame %d lands on frame %d."), Times.Scale, ToFileFrame(SourceEnd).Value, ToTargetFrame(FitEnd));
				}
				Messages.Infos.Add(Info);
				if (Options.Merge == EUSDAnimImportMerge::Insert)
				{
					Messages.Infos.Add(TEXT("Merge: Insert"));
				}
				else
				{
					Messages.Infos.Add(FString::Printf(TEXT("Merge: %s, weight %s"), Options.Merge == EUSDAnimImportMerge::Replace ? TEXT("Replace") : TEXT("Additive"),
						*FString::SanitizeFloat(Options.MergeWeight)));
				}
				return true;
			}

			TRange<FFrameNumber> ToTargetRange(const FUSDAnimSection& FileSection) const
			{
				TRange<FFrameNumber> Range = TRange<FFrameNumber>::All();
				if (FileSection.bHasStart)
				{
					Range.SetLowerBound(TRangeBound<FFrameNumber>::Inclusive(Times.ToTarget(FileSection.Start)));
				}
				if (FileSection.bHasEnd)
				{
					Range.SetUpperBound(TRangeBound<FFrameNumber>::Exclusive(Times.ToTarget(FileSection.End)));
				}
				return Range;
			}

			// Characters

			bool PairFileCharacters()
			{
				const UMovieScene& ConstMovieScene = *MovieScene;
				TArray<FGuid> CandidateBindings;
				if (Options.Target == EUSDAnimImportTarget::Selected)
				{
					for (const FGuid& Binding : Request.TargetBindings)
					{
						if (MovieScene->FindBinding(Binding))
						{
							CandidateBindings.AddUnique(FindCharacterRootBinding(*MovieScene, Binding));
						}
						else
						{
							Warn(FString::Printf(TEXT("Binding %s isn't in %s; it's skipped"), *Binding.ToString(), *Request.Sequence->GetPathName()));
						}
					}
					if (CandidateBindings.IsEmpty() && Request.CharacterTargets.IsEmpty())
					{
						Messages.Errors.Add(TEXT("No target bindings: select the bindings to import onto, or import with Target set to Match."));
						return false;
					}
				}
				else
				{
					for (const FMovieSceneBinding& Binding : ConstMovieScene.GetBindings())
					{
						const FGuid BindingGuid = Binding.GetObjectGuid();
						if (FindCharacterRootBinding(*MovieScene, BindingGuid) == BindingGuid)
						{
							CandidateBindings.Add(BindingGuid);
						}
					}
				}

				Targets.SetNum(File.Characters.Num());
				Result.Match.Characters.SetNum(File.Characters.Num());
				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					Result.Match.Characters[CharacterIndex].FileCharacterIndex = CharacterIndex;
					Result.Match.Characters[CharacterIndex].FileCharacterName = File.Characters[CharacterIndex].BindingName;
				}
				for (const TPair<int32, FGuid>& Chosen : Request.CharacterTargets)
				{
					ChooseTarget(Chosen.Key, Chosen.Value, CandidateBindings);
				}

				// The rules pair the characters that have no chosen target
				TArray<int32> RuleCharacters;
				TArray<FPairingIdentity> Characters;
				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					if (!Result.Match.Characters[CharacterIndex].bChosenTarget)
					{
						RuleCharacters.Add(CharacterIndex);
						Characters.Add(MakeCharacterIdentity(File.Characters[CharacterIndex]));
					}
				}
				TArray<FPairingIdentity> Candidates;
				for (const FGuid& Binding : CandidateBindings)
				{
					Candidates.Add(MakeCandidateIdentity(Binding));
				}
				TArray<FString> PairingWarnings;
				const TArray<FPairing> Pairings = PairCharacters(Characters, Candidates, Options.Target == EUSDAnimImportTarget::Selected, PairingWarnings);
				Messages.Warnings.Append(PairingWarnings);
				for (int32 Index = 0; Index < RuleCharacters.Num(); ++Index)
				{
					Result.Match.Characters[RuleCharacters[Index]].MatchedBy = Pairings[Index].MatchedBy;
					if (Candidates.IsValidIndex(Pairings[Index].CandidateIndex))
					{
						Targets[RuleCharacters[Index]].RootBinding = CandidateBindings[Pairings[Index].CandidateIndex];
					}
				}

				int32 NumPaired = 0;
				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					const FUSDAnimCharacter& Character = File.Characters[CharacterIndex];
					FCharacterTarget& Target = Targets[CharacterIndex];
					FUSDAnimCharacterMatch& Match = Result.Match.Characters[CharacterIndex];
					if (!Target.RootBinding.IsValid())
					{
						if (Target.bLeftOut)
						{
							Messages.Infos.Add(FString::Printf(TEXT("File character '%s' is left out."), *Character.BindingName));
						}
						else
						{
							Warn(FString::Printf(TEXT("File character '%s' isn't paired with a binding (%s); it isn't imported"), *Character.BindingName, *Match.MatchedBy));
						}
						continue;
					}
					Target.Actor = Cast<AActor>(FindFirstBoundObject(Target.RootBinding));
					Match.TargetBinding = Target.RootBinding;
					Match.TargetName = MovieScene->GetObjectDisplayName(Target.RootBinding).ToString();
					++NumPaired;
				}
				if (NumPaired == 0)
				{
					// Every character still gets its entry, unpaired
					for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
					{
						AddCharacterEntry(CharacterIndex);
					}
					Messages.Errors.Add(TEXT("None of the file's characters could be paired with a binding of the sequence."));
					return false;
				}
				return true;
			}

			/** Gives a file character the binding chosen for it, and takes that binding out of the candidates. */
			void ChooseTarget(int32 CharacterIndex, const FGuid& Binding, TArray<FGuid>& CandidateBindings)
			{
				if (!File.Characters.IsValidIndex(CharacterIndex))
				{
					Warn(FString::Printf(TEXT("The file has no character %d; the target chosen for it is ignored"), CharacterIndex));
					return;
				}
				FCharacterTarget& Target = Targets[CharacterIndex];
				FUSDAnimCharacterMatch& Match = Result.Match.Characters[CharacterIndex];
				Match.bChosenTarget = true;
				if (!Binding.IsValid())
				{
					Target.bLeftOut = true;
					Match.MatchedBy = TEXT("left out");
					return;
				}
				if (!MovieScene->FindBinding(Binding))
				{
					Match.MatchedBy = FString::Printf(TEXT("its chosen binding %s isn't in the sequence"), *Binding.ToString());
					return;
				}
				const FGuid RootBinding = FindCharacterRootBinding(*MovieScene, Binding);
				const bool bTaken = Targets.ContainsByPredicate([&RootBinding](const FCharacterTarget& Other)
				{
					return Other.RootBinding == RootBinding;
				});
				if (bTaken)
				{
					Match.MatchedBy = TEXT("its chosen binding is already another character's target");
					return;
				}
				Target.RootBinding = RootBinding;
				Match.MatchedBy = TEXT("chosen");
				CandidateBindings.Remove(RootBinding);
			}

			/** What pairing compares for a file character. */
			static FPairingIdentity MakeCharacterIdentity(const FUSDAnimCharacter& Character)
			{
				FPairingIdentity Identity;
				Identity.BindingGuid = Character.BindingGuid;
				Identity.ActorLabel = Character.ActorLabel;
				Identity.BindingName = Character.BindingName;
				Identity.ActorClassPath = Character.ActorClassPath;
				for (const FUSDAnimComponent& Component : Character.Components)
				{
					if (!Component.SkeletalMeshPath.IsEmpty())
					{
						Identity.SkeletalMeshPaths.AddUnique(Component.SkeletalMeshPath);
					}
					if (!Component.SkeletonPath.IsEmpty())
					{
						Identity.SkeletonPaths.AddUnique(Component.SkeletonPath);
					}
					for (const FUSDAnimTrack& Track : Component.Tracks)
					{
						if (Track.Kind != EUSDAnimTrackKind::ControlRig)
						{
							continue;
						}
						if (!Track.Rig.Asset.IsEmpty())
						{
							Identity.RigAssets.AddUnique(Track.Rig.Asset);
						}
						if (Track.Rig.VariantGuid.IsValid())
						{
							Identity.RigVariantGuids.AddUnique(Track.Rig.VariantGuid);
						}
					}
				}
				return Identity;
			}

			/** What pairing compares for a character binding of the sequence. */
			FPairingIdentity MakeCandidateIdentity(const FGuid& RootBinding) const
			{
				FPairingIdentity Identity;
				Identity.BindingGuid = RootBinding;
				UObject* BoundObject = FindFirstBoundObject(RootBinding);
				Identity.ActorLabel = GetActorLabel(BoundObject);
				Identity.BindingName = MovieScene->GetObjectDisplayName(RootBinding).ToString();
				if (const AActor* Actor = GetOwningActor(BoundObject))
				{
					Identity.ActorClassPath = Actor->GetClass()->GetPathName();
					const TInlineComponentArray<USkeletalMeshComponent*> SkeletalMeshComponents(Actor);
					for (const USkeletalMeshComponent* SkeletalMeshComponent : SkeletalMeshComponents)
					{
						const USkeletalMesh* Mesh = SkeletalMeshComponent ? SkeletalMeshComponent->GetSkeletalMeshAsset() : nullptr;
						if (!Mesh)
						{
							continue;
						}
						Identity.SkeletalMeshPaths.AddUnique(Mesh->GetPathName());
						if (const USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton())
						{
							Identity.SkeletonPaths.AddUnique(Skeleton->GetPathName());
						}
					}
				}
				for (const FGuid& Binding : GetCharacterBindings(*MovieScene, RootBinding))
				{
					for (UMovieSceneTrack* Track : MovieScene->FindTracks(UMovieSceneControlRigParameterTrack::StaticClass(), Binding))
					{
						const UMovieSceneControlRigParameterTrack* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(Track);
						const UControlRig* ControlRig = RigTrack ? RigTrack->GetControlRig() : nullptr;
						if (!ControlRig)
						{
							continue;
						}
						Identity.RigAssets.AddUnique(GetRigAsset(*ControlRig));
						const FGuid VariantGuid = ControlRig->GetAssetReference().GetVariant().Guid;
						if (VariantGuid.IsValid())
						{
							Identity.RigVariantGuids.AddUnique(VariantGuid);
						}
					}
				}
				return Identity;
			}

			/** The character's entry in the match report: its target and how it got it. */
			void AddCharacterEntry(int32 CharacterIndex)
			{
				const FUSDAnimCharacter& Character = File.Characters[CharacterIndex];
				const FCharacterTarget& Target = Targets[CharacterIndex];
				const FUSDAnimCharacterMatch& Match = Result.Match.Characters[CharacterIndex];
				EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;
				FString Detail;
				if (!Target.RootBinding.IsValid())
				{
					Status = Target.bLeftOut ? EUSDAnimMatchStatus::Skipped : EUSDAnimMatchStatus::Missing;
					Detail = Match.MatchedBy;
				}
				else
				{
					Detail = Match.bChosenTarget ? FString::Printf(TEXT("-> %s, chosen"), *Match.TargetName)
						: FString::Printf(TEXT("-> %s, paired by %s"), *Match.TargetName, *Match.MatchedBy);
				}
				const int32 EntryIndex = AddEntry(0, FString::Printf(TEXT("%s (%s)"), *Character.BindingName, *Character.ActorLabel), Status, Detail);
				Result.Match.Entries[EntryIndex].FileCharacterIndex = CharacterIndex;
			}

			/** Import Relative: evaluates the sequence once at the import frame, before the import changes anything, and keeps each actor root's transform there. */
			void CaptureRelativeStarts()
			{
				if (!Options.bImportRelative)
				{
					return;
				}
				bool bEvaluated = false;
				for (int32 CharacterIndex = 0; CharacterIndex < Targets.Num(); ++CharacterIndex)
				{
					const bool bHasRootTransformTrack = File.Characters[CharacterIndex].Components.ContainsByPredicate([](const FUSDAnimComponent& Component)
					{
						return Component.Kind == EUSDAnimComponentKind::ActorRoot && Component.Tracks.ContainsByPredicate([](const FUSDAnimTrack& Track)
						{
							return Track.Kind == EUSDAnimTrackKind::Transform;
						});
					});
					FCharacterTarget& Target = Targets[CharacterIndex];
					const USceneComponent* RootComponent = Target.Actor ? Target.Actor->GetRootComponent() : nullptr;
					if (!bHasRootTransformTrack || !RootComponent)
					{
						continue;
					}
					if (!bEvaluated)
					{
						Evaluator->EvaluateAtTick(FFrameTime(Times.Start));
						bEvaluated = true;
					}
					Target.RelativeStartValues = ToTransformChannelValues(RootComponent->GetRelativeLocation(), RootComponent->GetRelativeRotation(), RootComponent->GetRelativeScale3D());
					Target.WorldStartValues = ToTransformChannelValues(RootComponent->GetComponentLocation(), RootComponent->GetComponentRotation(), RootComponent->GetComponentScale());
				}
			}

			void ImportCharacter(int32 CharacterIndex)
			{
				AddCharacterEntry(CharacterIndex);
				const FUSDAnimCharacter& Character = File.Characters[CharacterIndex];
				FCharacterTarget& Target = Targets[CharacterIndex];
				if (!Target.RootBinding.IsValid())
				{
					return;
				}

				Target.Components.SetNum(Character.Components.Num());
				for (int32 ComponentIndex = 0; ComponentIndex < Character.Components.Num(); ++ComponentIndex)
				{
					ImportComponent(CharacterIndex, ComponentIndex);
				}
			}

			/** The component's binding: the actor binding for the actor root, else a child binding by GUID or object name, created when allowed. */
			FGuid MatchComponent(int32 CharacterIndex, const FUSDAnimComponent& Component, EUSDAnimMatchStatus& OutStatus, FString& OutDetail)
			{
				const FCharacterTarget& Target = Targets[CharacterIndex];
				OutStatus = EUSDAnimMatchStatus::Matched;
				if (Component.Kind == EUSDAnimComponentKind::ActorRoot)
				{
					return Target.RootBinding;
				}

				FGuid ByName;
				for (int32 Index = 0; Index < MovieScene->GetPossessableCount(); ++Index)
				{
					const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(Index);
					if (Possessable.GetParent() != Target.RootBinding)
					{
						continue;
					}
					if (Possessable.GetGuid() == Component.BindingGuid)
					{
						return Possessable.GetGuid();
					}
					const UObject* Bound = FindFirstBoundObject(Possessable.GetGuid());
					if (!ByName.IsValid() && Bound && Bound->GetName() == Component.Name)
					{
						ByName = Possessable.GetGuid();
					}
				}
				if (ByName.IsValid())
				{
					return ByName;
				}

				USceneComponent* SceneComponent = FindSceneComponent(Target.Actor, Component.Name);
				if (!SceneComponent)
				{
					OutStatus = EUSDAnimMatchStatus::Missing;
					OutDetail = TEXT("The actor has no component with this name");
					return FGuid();
				}
				if (!Options.bCreateMissingData || !Sequencer.IsValid())
				{
					OutStatus = EUSDAnimMatchStatus::Missing;
					OutDetail = Options.bCreateMissingData ? TEXT("Creating its binding needs the sequence open in Sequencer") : TEXT("The sequence has no binding for it");
					return FGuid();
				}
				OutStatus = EUSDAnimMatchStatus::WillCreate;
				return bPreview ? FGuid() : Sequencer->GetHandleToObject(SceneComponent, true);
			}

			void ImportComponent(int32 CharacterIndex, int32 ComponentIndex)
			{
				const FUSDAnimComponent& Component = File.Characters[CharacterIndex].Components[ComponentIndex];
				FComponentTarget& ComponentTarget = Targets[CharacterIndex].Components[ComponentIndex];
				EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;
				FString Detail;
				ComponentTarget.Binding = MatchComponent(CharacterIndex, Component, Status, Detail);
				const FString KindName = StaticEnum<EUSDAnimComponentKind>()->GetNameStringByValue(static_cast<int64>(Component.Kind));
				AddEntry(1, FString::Printf(TEXT("%s %s"), *KindName, *Component.Name), Status, Detail);
				ComponentTarget.Tracks.SetNum(Component.Tracks.Num());
				if (!ComponentTarget.Binding.IsValid())
				{
					if (Status == EUSDAnimMatchStatus::WillCreate)
					{
						for (const FUSDAnimTrack& FileTrack : Component.Tracks)
						{
							AddEntry(2, TrackLabel(FileTrack), EUSDAnimMatchStatus::WillCreate);
						}
					}
					else if (Status == EUSDAnimMatchStatus::Missing)
					{
						Warn(FString::Printf(TEXT("Component '%s' of '%s' isn't imported: %s"), *Component.Name, *File.Characters[CharacterIndex].BindingName, *Detail));
					}
					return;
				}
				ComponentTarget.BoundObject = FindFirstBoundObject(ComponentTarget.Binding);

				for (int32 TrackIndex = 0; TrackIndex < Component.Tracks.Num(); ++TrackIndex)
				{
					const FFileRef Ref{ CharacterIndex, ComponentIndex, TrackIndex };
					switch (Component.Tracks[TrackIndex].Kind)
					{
					case EUSDAnimTrackKind::ControlRig:
						ImportControlRigTrack(Ref);
						break;
					case EUSDAnimTrackKind::Transform:
						ImportTransformTrack(Ref);
						break;
					case EUSDAnimTrackKind::Attach:
						ImportAttachTrack(Ref);
						break;
					}
				}
			}

			static FString TrackLabel(const FUSDAnimTrack& FileTrack)
			{
				switch (FileTrack.Kind)
				{
				case EUSDAnimTrackKind::ControlRig:
					return FString::Printf(TEXT("Control Rig %s"), *FSoftObjectPath(FileTrack.Rig.Asset).GetAssetName());
				case EUSDAnimTrackKind::Transform:
					return TEXT("Transform");
				default:
					return TEXT("Attach");
				}
			}

			static FString SectionLabel(const FUSDAnimSection& FileSection)
			{
				const FString BlendType = StaticEnum<EMovieSceneBlendType>()->GetNameStringByValue(static_cast<int64>(FileSection.BlendType));
				return FString::Printf(TEXT("Section row %d (%s)"), FileSection.RowIndex, *BlendType);
			}

			const FUSDAnimComponent& GetFileComponent(const FFileRef& Ref) const
			{
				return File.Characters[Ref.Character].Components[Ref.Component];
			}

			const FUSDAnimTrack& GetFileTrack(const FFileRef& Ref) const
			{
				return GetFileComponent(Ref).Tracks[Ref.Track];
			}

			FComponentTarget& GetComponentTarget(const FFileRef& Ref)
			{
				return Targets[Ref.Character].Components[Ref.Component];
			}

			FTrackTarget& GetTrackTarget(const FFileRef& Ref)
			{
				return GetComponentTarget(Ref).Tracks[Ref.Track];
			}

			// Anim layers

			/** Whether the character has a section in the layer that meets the frames that import. */
			bool HasSectionInLayer(const FUSDAnimCharacter& Character, int32 LayerIndex) const
			{
				for (const FUSDAnimComponent& Component : Character.Components)
				{
					for (const FUSDAnimTrack& Track : Component.Tracks)
					{
						const bool bInLayer = Track.Kind != EUSDAnimTrackKind::Attach && Track.Sections.ContainsByPredicate([this, LayerIndex](const FUSDAnimSection& Section)
						{
							return Section.LayerIndex == LayerIndex && IsInSourceRange(Section);
						});
						if (bInLayer)
						{
							return true;
						}
					}
				}
				return false;
			}

			/** The index of the layer above Base with this name, ignoring case, or INDEX_NONE. */
			static int32 FindLayerByName(const TArray<FString>& LayerNames, const FString& Name)
			{
				for (int32 Index = 1; Index < LayerNames.Num(); ++Index)
				{
					if (LayerNames[Index].Equals(Name, ESearchCase::IgnoreCase))
					{
						return Index;
					}
				}
				return INDEX_NONE;
			}

			static TArray<FString> GetLayerNames()
			{
				TArray<FString> Names;
				const int32 NumLayers = UControlRigSequencerEditorLibrary::GetAnimLayers(false).Num();
				for (int32 Index = 0; Index < NumLayers; ++Index)
				{
					Names.Add(UControlRigSequencerEditorLibrary::GetAnimLayerProperties(Index).Name);
				}
				return Names;
			}

			/** Decides the target layer of each file layer above Base and adds their report entries. Base sections go on their tracks' first sections. */
			void PlanAnimLayers()
			{
				LayerTargets.SetNum(File.Layers.Num());
				if (File.Layers.IsEmpty())
				{
					return;
				}
				if (!Options.bImportAnimLayers)
				{
					Messages.Infos.Add(TEXT("Importing anim layers is off, so layered sections go on their file rows."));
					return;
				}
				if (!bLibrarySequencer)
				{
					Warn(TEXT("Anim layers are imported only when the sequence is open in Sequencer, so layered sections go on their file rows"));
					return;
				}

				const TArray<FString> LayerNames = GetLayerNames();
				for (int32 Index = 0; Index < LayerNames.Num() && KeyedLayerBefore == INDEX_NONE; ++Index)
				{
					if (UControlRigSequencerEditorLibrary::GetAnimLayerProperties(Index).bKeyed)
					{
						KeyedLayerBefore = Index;
					}
				}
				if (!bPreview)
				{
					NoteSectionsToKey();
				}

				const bool bSourceSequence = File.Header.SequencePath == Request.Sequence->GetPathName();
				for (int32 LayerIndex = 0; LayerIndex < File.Layers.Num(); ++LayerIndex)
				{
					const FUSDAnimLayer& FileLayer = File.Layers[LayerIndex];
					if (FileLayer.Type == EUSDAnimLayerType::Base)
					{
						continue;
					}
					FLayerTarget& LayerTarget = LayerTargets[LayerIndex];
					int32 MovedCharacter = INDEX_NONE;
					for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
					{
						const FGuid& TargetBinding = Targets[CharacterIndex].RootBinding;
						if (!TargetBinding.IsValid() || !HasSectionInLayer(File.Characters[CharacterIndex], LayerIndex))
						{
							continue;
						}
						LayerTarget.bImported = true;
						if (MovedCharacter == INDEX_NONE && (!bSourceSequence || TargetBinding != File.Characters[CharacterIndex].BindingGuid))
						{
							MovedCharacter = CharacterIndex;
						}
					}

					const FString Label = FString::Printf(TEXT("Anim layer %s"), *FileLayer.Name);
					if (!LayerTarget.bImported)
					{
						LayerTarget.EntryIndex = AddEntry(0, Label, EUSDAnimMatchStatus::Skipped, TEXT("no paired character has sections in it"));
						continue;
					}
					// Characters on other bindings, or in a sequence other than the file's source, get a layer of their own
					LayerTarget.Name = MovedCharacter == INDEX_NONE ? FileLayer.Name
						: FString::Printf(TEXT("%s %s"), *MovieScene->GetObjectDisplayName(Targets[MovedCharacter].RootBinding).ToString(), *FileLayer.Name);
					LayerTarget.Index = FindLayerByName(LayerNames, LayerTarget.Name);
					LayerTarget.bExists = LayerTarget.Index != INDEX_NONE;
					if (LayerTarget.bExists)
					{
						LayerSections.Append(UControlRigSequencerEditorLibrary::GetAnimLayerSections(LayerTarget.Index));
					}
					LayerTarget.EntryIndex = AddEntry(0, Label, LayerTarget.bExists ? EUSDAnimMatchStatus::Matched : EUSDAnimMatchStatus::WillCreate,
						FString::Printf(TEXT("-> %s%s"), *LayerTarget.Name, LayerTarget.bExists ? TEXT("") : TEXT(" (new)")));
				}
				bImportLayers = true;
			}

			/** The controls and objects of a layer's file sections, as the anim layer functions take them. */
			void GatherLayerItems(const FLayerTarget& LayerTarget, TArray<FControlRigAnimLayerControls>& OutControls, TArray<FMovieSceneBindingProxy>& OutObjects)
			{
				for (const FFileRef& Ref : LayerTarget.Sections)
				{
					const FTrackTarget& TrackTarget = GetTrackTarget(Ref);
					if (TrackTarget.ControlRig)
					{
						FControlRigAnimLayerControls* Item = OutControls.FindByPredicate([&TrackTarget](const FControlRigAnimLayerControls& Existing)
						{
							return Existing.ControlRig == TrackTarget.ControlRig;
						});
						if (!Item)
						{
							Item = &OutControls.AddDefaulted_GetRef();
							Item->ControlRig = TrackTarget.ControlRig;
						}
						for (const FUSDAnimControl& FileControl : GetFileTrack(Ref).Sections[Ref.Section].Controls)
						{
							const FControlTarget* Target = TrackTarget.Controls.Find(FileControl.Name);
							if (Target && Target->IsImported())
							{
								Item->ControlNames.AddUnique(Target->Name);
							}
						}
					}
					else if (Cast<UMovieScene3DTransformTrack>(TrackTarget.Track))
					{
						const FGuid& Binding = GetComponentTarget(Ref).Binding;
						if (FindFirstBoundObject(Binding))
						{
							OutObjects.AddUnique(FMovieSceneBindingProxy(Binding, Request.Sequence));
						}
					}
				}
				OutControls.RemoveAll([](const FControlRigAnimLayerControls& Item)
				{
					return Item.ControlNames.IsEmpty();
				});
			}

			/** Gives a layer the import created the file layer's name, type and mute; its lock is set after the keys. */
			void SetCreatedLayerProperties(const FLayerTarget& LayerTarget, const FUSDAnimLayer& FileLayer)
			{
				FControlRigAnimLayerProperties Properties = UControlRigSequencerEditorLibrary::GetAnimLayerProperties(LayerTarget.Index);
				if (!LayerTarget.Name.TrimStartAndEnd().IsEmpty())
				{
					Properties.Name = LayerTarget.Name;
				}
				Properties.Type = FileLayer.Type == EUSDAnimLayerType::Override ? EControlRigAnimLayerType::Override : EControlRigAnimLayerType::Additive;
				Properties.bActive = FileLayer.bActive;
				UControlRigSequencerEditorLibrary::SetAnimLayerProperties(LayerTarget.Index, Properties);
			}

			/** Gives each layered file section its object's section in the layer; one without goes on its file row. */
			void AssignLayerSections(const FLayerTarget& LayerTarget, const TArray<UMovieSceneSection*>& Sections, const TArray<UMovieSceneSection*>& SectionsBefore)
			{
				const FString Detail = FString::Printf(TEXT("in anim layer %s"), *LayerTarget.Name);
				for (const FFileRef& Ref : LayerTarget.Sections)
				{
					FTrackTarget& TrackTarget = GetTrackTarget(Ref);
					FSectionTarget& SectionTarget = TrackTarget.Sections[Ref.Section];
					UMovieSceneSection* const* Found = Sections.FindByPredicate([&TrackTarget](const UMovieSceneSection* Section)
					{
						return Section && Section->GetTypedOuter<UMovieSceneTrack>() == TrackTarget.Track;
					});
					if (bPreview)
					{
						SectionTarget.bLayered = true;
						SetEntryStatus(SectionTarget.EntryIndex, Found ? EUSDAnimMatchStatus::Matched : EUSDAnimMatchStatus::WillCreate, Detail);
						continue;
					}
					if (!Found || AssignedLayerSections.Contains(*Found))
					{
						Warn(FString::Printf(TEXT("A section of %s of '%s' couldn't be put in anim layer '%s', so it goes on its file row"),
							*TrackLabel(GetFileTrack(Ref)), *GetFileComponent(Ref).Name, *LayerTarget.Name));
						continue;
					}
					AssignedLayerSections.Add(*Found);
					SectionTarget.Section = *Found;
					SectionTarget.bLayered = true;
					SectionTarget.bCreated = !SectionsBefore.Contains(*Found);
					if (SectionTarget.bCreated)
					{
						CreatedSections.Add(*Found);
					}
					SetEntryStatus(SectionTarget.EntryIndex, SectionTarget.bCreated ? EUSDAnimMatchStatus::WillCreate : EUSDAnimMatchStatus::Matched, Detail);
				}
			}

			/**
			 * Creates the anim layers the file's layered sections need and adds the controls and objects the layers don't have yet, with
			 * the Control Rig library's versions of the panel's Add Layer and Add Selected, then gives each layered section its layer's section.
			 */
			void ImportAnimLayers()
			{
				if (!bImportLayers)
				{
					return;
				}
				// The first layer adds the sequence's anim layer data
				if (!bPreview)
				{
					Request.Sequence->Modify();
				}
				for (int32 LayerIndex = 0; LayerIndex < LayerTargets.Num(); ++LayerIndex)
				{
					FLayerTarget& LayerTarget = LayerTargets[LayerIndex];
					if (!LayerTarget.bImported)
					{
						continue;
					}
					// A preview doesn't create tracks, so the sections of the tracks it would create aren't noted
					if (LayerTarget.Sections.IsEmpty())
					{
						if (!bPreview)
						{
							SetEntryStatus(LayerTarget.EntryIndex, EUSDAnimMatchStatus::Skipped, TEXT("none of its tracks is imported"));
						}
						continue;
					}
					TArray<UMovieSceneSection*> SectionsBefore;
					if (!bPreview)
					{
						TArray<FControlRigAnimLayerControls> Controls;
						TArray<FMovieSceneBindingProxy> Objects;
						GatherLayerItems(LayerTarget, Controls, Objects);
						const bool bHasItems = !Controls.IsEmpty() || !Objects.IsEmpty();
						if (!bHasItems)
						{
							SetEntryStatus(LayerTarget.EntryIndex, EUSDAnimMatchStatus::Skipped, TEXT("none of its controls or objects is imported"));
						}
						// Also finds a layer this import created for an earlier file layer of the same name
						LayerTarget.Index = FindLayerByName(GetLayerNames(), LayerTarget.Name);
						if (LayerTarget.Index != INDEX_NONE)
						{
							SectionsBefore = UControlRigSequencerEditorLibrary::GetAnimLayerSections(LayerTarget.Index);
							if (bHasItems)
							{
								UControlRigSequencerEditorLibrary::AddControlsAndObjectsToAnimLayer(LayerTarget.Index, Controls, Objects);
								bLayersChanged = true;
							}
						}
						else if (bHasItems)
						{
							LayerTarget.Index = UControlRigSequencerEditorLibrary::AddAnimLayerFromControlsAndObjects(Controls, Objects);
							LayerTarget.bCreated = LayerTarget.Index != INDEX_NONE;
							bLayersChanged = true;
							if (LayerTarget.bCreated)
							{
								SetCreatedLayerProperties(LayerTarget, File.Layers[LayerIndex]);
							}
						}
					}
					const TArray<UMovieSceneSection*> Sections = LayerTarget.Index != INDEX_NONE ? UControlRigSequencerEditorLibrary::GetAnimLayerSections(LayerTarget.Index) : TArray<UMovieSceneSection*>();
					LayerSections.Append(Sections);
					AssignLayerSections(LayerTarget, Sections, SectionsBefore);
				}
			}

			/**
			 * Locks the layers the import created whose file layers are locked. Tracks that were in the sequence key the sections they keyed
			 * before; tracks the import created key the file's keyed layer when the import created that layer, else the layer that was keyed.
			 */
			void FinishAnimLayers()
			{
				if (!bLayersChanged)
				{
					return;
				}
				const int32 NumLayers = UControlRigSequencerEditorLibrary::GetAnimLayers(false).Num();
				int32 KeyedLayer = KeyedLayerBefore != INDEX_NONE ? KeyedLayerBefore : 0;
				for (int32 LayerIndex = 0; LayerIndex < LayerTargets.Num(); ++LayerIndex)
				{
					const FUSDAnimLayer& FileLayer = File.Layers[LayerIndex];
					const FLayerTarget& LayerTarget = LayerTargets[LayerIndex];
					if (!LayerTarget.bCreated || LayerTarget.Index >= NumLayers)
					{
						continue;
					}
					if (FileLayer.bKeyed)
					{
						KeyedLayer = LayerTarget.Index;
					}
					if (FileLayer.bLocked)
					{
						FControlRigAnimLayerProperties Properties = UControlRigSequencerEditorLibrary::GetAnimLayerProperties(LayerTarget.Index);
						Properties.bLock = true;
						UControlRigSequencerEditorLibrary::SetAnimLayerProperties(LayerTarget.Index, Properties);
					}
				}

				const TArray<UMovieSceneSection*> KeyedLayerSections = KeyedLayer < NumLayers ? UControlRigSequencerEditorLibrary::GetAnimLayerSections(KeyedLayer) : TArray<UMovieSceneSection*>();
				const UMovieScene& ConstMovieScene = *MovieScene;
				for (const FMovieSceneBinding& Binding : ConstMovieScene.GetBindings())
				{
					for (UMovieSceneTrack* Track : Binding.GetTracks())
					{
						if (!Track)
						{
							continue;
						}
						if (const FSectionsToKey* Before = SectionsToKeyBefore.Find(Track))
						{
							RestoreSectionsToKey(*Track, *Before);
						}
						else
						{
							KeyLayerSection(*Track, KeyedLayerSections);
						}
					}
				}
			}

			static TArray<FName> GetRigControlNames(const UMovieSceneControlRigParameterTrack& Track)
			{
				TArray<FName> Names;
				const UControlRig* ControlRig = Track.GetControlRig();
				if (const URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr)
				{
					for (const FRigElementKey& Key : Hierarchy->GetControlKeys(false))
					{
						Names.Add(Key.Name);
					}
				}
				return Names;
			}

			/** Notes the sections the sequence's tracks key, which adding anim layers changes. */
			void NoteSectionsToKey()
			{
				const UMovieScene& ConstMovieScene = *MovieScene;
				for (const FMovieSceneBinding& Binding : ConstMovieScene.GetBindings())
				{
					for (UMovieSceneTrack* Track : Binding.GetTracks())
					{
						if (!Track || Track->GetAllSections().IsEmpty())
						{
							continue;
						}
						FSectionsToKey& Before = SectionsToKeyBefore.Add(Track);
						Before.Section = Track->GetSectionToKey();
						if (const UMovieSceneControlRigParameterTrack* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(Track))
						{
							for (const FName& Name : GetRigControlNames(*RigTrack))
							{
								Before.ControlSections.Add(Name, RigTrack->GetSectionToKey(Name));
							}
						}
					}
				}
			}

			/** Puts back the sections a track that was in the sequence keyed before the import. */
			static void RestoreSectionsToKey(UMovieSceneTrack& Track, const FSectionsToKey& Before)
			{
				if (UMovieSceneControlRigParameterTrack* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(&Track))
				{
					for (const TPair<FName, UMovieSceneSection*>& Control : Before.ControlSections)
					{
						if (Control.Value && RigTrack->GetSectionToKey(Control.Key) != Control.Value)
						{
							RigTrack->SetSectionToKey(Control.Value, Control.Key);
						}
					}
				}
				else if (Track.GetSectionToKey() != Before.Section)
				{
					Track.Modify();
					Track.SetSectionToKey(Before.Section);
				}
			}

			/** Makes a track the import created key its section in the layer, else its first section. */
			static void KeyLayerSection(UMovieSceneTrack& Track, const TArray<UMovieSceneSection*>& LayerSectionsToKey)
			{
				const TArray<UMovieSceneSection*>& TrackSections = Track.GetAllSections();
				if (TrackSections.IsEmpty())
				{
					return;
				}
				UMovieSceneSection* const* InLayer = LayerSectionsToKey.FindByPredicate([&Track](const UMovieSceneSection* Section)
				{
					return Section && Section->GetTypedOuter<UMovieSceneTrack>() == &Track;
				});
				UMovieSceneSection* Keyed = InLayer ? *InLayer : TrackSections[0];
				if (UMovieSceneControlRigParameterTrack* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(&Track))
				{
					// Controls that the layer's section masks key the first section
					const UMovieSceneControlRigParameterSection* KeyedRigSection = Cast<UMovieSceneControlRigParameterSection>(Keyed);
					for (const FName& Name : GetRigControlNames(*RigTrack))
					{
						UMovieSceneSection* ControlSection = KeyedRigSection && KeyedRigSection->GetControlNameMask(Name) ? Keyed : TrackSections[0];
						if (RigTrack->GetSectionToKey(Name) != ControlSection)
						{
							RigTrack->SetSectionToKey(ControlSection, Name);
						}
					}
				}
				else if (Track.GetSectionToKey() != Keyed && (InLayer || Track.GetSectionToKey()))
				{
					Track.Modify();
					Track.SetSectionToKey(Keyed);
				}
			}

			/** The target sections and key plans of every paired track's file sections that go into anim layers, or of those that don't. */
			void ImportSections(bool bLayerSections)
			{
				for (int32 CharacterIndex = 0; CharacterIndex < Targets.Num(); ++CharacterIndex)
				{
					for (int32 ComponentIndex = 0; ComponentIndex < Targets[CharacterIndex].Components.Num(); ++ComponentIndex)
					{
						const FUSDAnimComponent& Component = File.Characters[CharacterIndex].Components[ComponentIndex];
						for (int32 TrackIndex = 0; TrackIndex < Targets[CharacterIndex].Components[ComponentIndex].Tracks.Num(); ++TrackIndex)
						{
							const FFileRef Ref{ CharacterIndex, ComponentIndex, TrackIndex };
							if (Component.Tracks[TrackIndex].Kind == EUSDAnimTrackKind::ControlRig)
							{
								ImportControlRigSections(Ref, bLayerSections);
							}
							else if (Component.Tracks[TrackIndex].Kind == EUSDAnimTrackKind::Transform)
							{
								ImportTransformSections(Ref, bLayerSections);
							}
						}
					}
				}
			}

			// Sections

			/** Creates a section the way Sequencer's Add Section places it, on the file's row without moving other rows. */
			UMovieSceneSection* CreateSection(UMovieSceneTrack& Track, int32 RowIndex, EMovieSceneBlendType BlendType)
			{
				UMovieSceneSection* NewSection = Track.CreateNewSection();
				if (!NewSection)
				{
					return nullptr;
				}
				int32 OverlapPriority = 0;
				for (const UMovieSceneSection* Existing : Track.GetAllSections())
				{
					OverlapPriority = FMath::Max(Existing->GetOverlapPriority() + 1, OverlapPriority);
				}
				Track.Modify();
				NewSection->SetRange(TRange<FFrameNumber>::All());
				NewSection->SetOverlapPriority(OverlapPriority);
				NewSection->SetRowIndex(RowIndex);
				NewSection->SetBlendType(BlendType);
				Track.AddSection(*NewSection);
				Track.UpdateEasing();
				CreatedSections.Add(NewSection);
				return NewSection;
			}

			/** The target section of a file section: an unused one on the same row, or a new one when allowed. */
			FSectionTarget MatchSection(FTrackTarget& TrackTarget, const FUSDAnimSection& FileSection, TSet<UMovieSceneSection*>& UsedSections, EUSDAnimMatchStatus& OutStatus)
			{
				FSectionTarget Target;
				UMovieSceneTrack& Track = *TrackTarget.Track;
				// A new track's own first section takes the first file section, whatever its row
				if (TrackTarget.bCreated && UsedSections.IsEmpty() && Track.GetAllSections().Num() == 1 && CreatedSections.Contains(Track.GetAllSections()[0]))
				{
					Target.Section = Track.GetAllSections()[0];
				}
				for (UMovieSceneSection* Candidate : Track.GetAllSections())
				{
					if (Target.Section)
					{
						break;
					}
					if (Candidate && !UsedSections.Contains(Candidate) && !LayerSections.Contains(Candidate) && Candidate->GetRowIndex() == FileSection.RowIndex)
					{
						Target.Section = Candidate;
					}
				}
				if (Target.Section)
				{
					UsedSections.Add(Target.Section);
					Target.bCreated = CreatedSections.Contains(Target.Section);
					OutStatus = Target.bCreated ? EUSDAnimMatchStatus::WillCreate : EUSDAnimMatchStatus::Matched;
					return Target;
				}
				if (!Options.bCreateMissingData)
				{
					OutStatus = EUSDAnimMatchStatus::Missing;
					return Target;
				}
				OutStatus = EUSDAnimMatchStatus::WillCreate;
				if (bPreview)
				{
					return Target;
				}
				Target.Section = CreateSection(Track, FileSection.RowIndex, FileSection.BlendType);
				Target.bCreated = Target.Section != nullptr;
				if (Target.Section)
				{
					UsedSections.Add(Target.Section);
				}
				return Target;
			}

			/** Whether a file section's range meets the frames that import; always, unless a source range narrower than the export range clips them. */
			bool IsInSourceRange(const FUSDAnimSection& FileSection) const
			{
				if (!Times.bClipToRange)
				{
					return true;
				}
				return (!FileSection.bHasStart || FileSection.Start < Times.FileStart + Times.FileLength) && (!FileSection.bHasEnd || FileSection.End > Times.FileStart);
			}

			/** Adds a Skipped entry for a file track whose sections are all outside the source range; true for such a track. */
			bool SkipTrackOutsideSourceRange(const FFileRef& Ref)
			{
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				const bool bInRange = !Times.bClipToRange || FileTrack.Sections.ContainsByPredicate([this](const FUSDAnimSection& FileSection)
				{
					return IsInSourceRange(FileSection);
				});
				if (bInRange)
				{
					return false;
				}
				GetTrackTarget(Ref).EntryIndex = AddEntry(2, TrackLabel(FileTrack), EUSDAnimMatchStatus::Skipped, TEXT("outside the source range"));
				return true;
			}

			/** Whether a file constraint is keyed in the source range or active at its first frame. */
			bool HasStateInSourceRange(const FUSDAnimChannel& Active) const
			{
				if (Active.Times.ContainsByPredicate([this](int32 Time)
				{
					return Times.IsInRange(Time);
				}))
				{
					return true;
				}
				// Read as Sequencer reads a constraint: inactive before its first key
				FMovieSceneConstraintChannel Channel;
				CopyToChannel(Active, Channel);
				bool bActive = false;
				return Channel.Evaluate(FFrameTime(Times.FileStart), bActive) && bActive;
			}

			/** Adds the report entry of a file section, and notes a layered section for its anim layer. */
			void AddSectionEntry(const FFileRef& Ref, int32 SectionIndex)
			{
				const FUSDAnimSection& FileSection = GetFileTrack(Ref).Sections[SectionIndex];
				FSectionTarget& SectionTarget = GetTrackTarget(Ref).Sections[SectionIndex];
				SectionTarget.EntryIndex = AddEntry(3, SectionLabel(FileSection), EUSDAnimMatchStatus::Matched);
				if (!IsInSourceRange(FileSection))
				{
					SectionTarget.bOutsideSourceRange = true;
					SetEntryStatus(SectionTarget.EntryIndex, EUSDAnimMatchStatus::Skipped, TEXT("outside the source range"));
					return;
				}
				if (LayerTargets.IsValidIndex(FileSection.LayerIndex) && LayerTargets[FileSection.LayerIndex].bImported)
				{
					LayerTargets[FileSection.LayerIndex].Sections.Add(FFileRef{ Ref.Character, Ref.Component, Ref.Track, SectionIndex });
					SectionTarget.bToLayer = true;
				}
			}

			void SetEntryStatus(int32 EntryIndex, EUSDAnimMatchStatus Status, const FString& Detail = FString())
			{
				if (Result.Match.Entries.IsValidIndex(EntryIndex))
				{
					Result.Match.Entries[EntryIndex].Status = Status;
					Result.Match.Entries[EntryIndex].Detail = Detail;
				}
			}

			/** The target section of a file section that the layer step didn't put in an anim layer. */
			void MatchUnlayeredSection(FTrackTarget& TrackTarget, FSectionTarget& SectionTarget, const FUSDAnimSection& FileSection)
			{
				if (SectionTarget.bLayered)
				{
					return;
				}
				EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;
				const FSectionTarget Matched = MatchSection(TrackTarget, FileSection, TrackTarget.UsedSections, Status);
				SectionTarget.Section = Matched.Section;
				SectionTarget.bCreated = Matched.bCreated;
				SetEntryStatus(SectionTarget.EntryIndex, Status);
			}

			/** Gives a section the import creates the file section's properties; existing sections keep theirs. A layered section keeps the row, blend type, row name, mute and lock of its layer. */
			void ApplyCreatedSection(UMovieSceneTrack& Track, UMovieSceneSection& Section, const FUSDAnimSection& FileSection, bool bLayered)
			{
				Section.Modify();
				if (!bLayered)
				{
					Section.SetBlendType(FileSection.BlendType);
					Section.SetRowIndex(FileSection.RowIndex);
				}
				// A source range narrower than the export range clips the section to it
				Section.SetRange(Times.bClipToRange ? TRange<FFrameNumber>::Intersection(ToTargetRange(FileSection), TRange<FFrameNumber>(Times.Start, Times.Start + Times.Length))
					: ToTargetRange(FileSection));
				Section.SetIsActive(FileSection.bActive);
				Section.SetCompletionMode(FileSection.CompletionMode);
				Section.SetPreRollFrames(ToTargetDuration(FileSection.PreRoll));
				Section.SetPostRollFrames(ToTargetDuration(FileSection.PostRoll));
				if (FileSection.bHasTimecode)
				{
					// The file's timecode counts frames at its display rate and the section's at the sequence's, so it is converted to label the same time
					FTimecode Timecode = FileSection.Timecode;
					const FFrameRate TargetRate = MovieScene->GetDisplayRate();
					if (File.Header.DisplayRate != TargetRate)
					{
						const FFrameTime FileFrames(Timecode.ToFrameNumber(File.Header.DisplayRate), Timecode.Subframe);
						Timecode = FTimecode::FromFrameTime(FFrameRate::TransformTime(FileFrames, File.Header.DisplayRate, TargetRate), TargetRate);
					}
					Section.TimecodeSource = FMovieSceneTimecodeSource(Timecode);
				}
				if (FileSection.bEaseInManual)
				{
					Section.Easing.bManualEaseIn = true;
					Section.Easing.ManualEaseInDuration = ToTargetDuration(FileSection.EaseIn);
				}
				if (FileSection.bEaseOutManual)
				{
					Section.Easing.bManualEaseOut = true;
					Section.Easing.ManualEaseOutDuration = ToTargetDuration(FileSection.EaseOut);
				}
				if (UObject* EaseIn = MakeEasingFunction(Section, FileSection.EaseInFunction, Section.Easing.EaseIn))
				{
					Section.Easing.EaseIn = TScriptInterface<IMovieSceneEasingFunction>(EaseIn);
				}
				if (UObject* EaseOut = MakeEasingFunction(Section, FileSection.EaseOutFunction, Section.Easing.EaseOut))
				{
					Section.Easing.EaseOut = TScriptInterface<IMovieSceneEasingFunction>(EaseOut);
				}

				if (!bLayered)
				{
					if (UMovieSceneNameableTrack* NameableTrack = Cast<UMovieSceneNameableTrack>(&Track); NameableTrack && !FileSection.RowDisplayName.IsEmpty())
					{
						NameableTrack->SetTrackRowDisplayName(FText::FromString(FileSection.RowDisplayName), FileSection.RowIndex);
					}
					// Only a row the import fills alone takes the file's row mute
					const bool bRowShared = Track.GetAllSections().ContainsByPredicate([this, &FileSection](UMovieSceneSection* Other)
					{
						return Other->GetRowIndex() == FileSection.RowIndex && !CreatedSections.Contains(Other);
					});
					if (!bRowShared)
					{
						Track.SetRowEvalDisabled(FileSection.bRowEvalDisabled, FileSection.RowIndex);
					}
					if (FileSection.bLocked)
					{
						SectionsToLock.Add(&Section);
					}
				}
				Track.UpdateEasing();
			}

			/** Notes an existing section that receives data: Insert moves its bounds after the import frame, and both merges grow it to hold the imported range. */
			void MarkInsertSection(UMovieSceneSection& Section, const FUSDAnimSection* FileSection)
			{
				if (CreatedSections.Contains(&Section))
				{
					return;
				}
				TRange<FFrameNumber>* Range = PendingRanges.Find(&Section);
				if (!Range)
				{
					Section.Modify();
					// Also the section's custom time warp, whose curve Insert shifts with the section's keys
					if (UMovieSceneTimeWarpGetter* TimeWarp = GetCustomTimeWarp(Section))
					{
						TimeWarp->Modify();
					}
					PendingRangeOrigins.Add(&Section, GetRelativeOrigin(Section));
					TRange<FFrameNumber> Moved = Section.GetRange();
					if (Options.Merge == EUSDAnimImportMerge::Insert)
					{
						if (Moved.HasLowerBound() && Moved.GetLowerBoundValue() > Times.Start)
						{
							Moved.SetLowerBoundValue(Moved.GetLowerBoundValue() + Times.Length);
						}
						if (Moved.HasUpperBound() && Moved.GetUpperBoundValue() > Times.Start)
						{
							Moved.SetUpperBoundValue(Moved.GetUpperBoundValue() + Times.Length);
						}
					}
					Range = &PendingRanges.Add(&Section, Moved);
				}
				if (FileSection)
				{
					const TRange<FFrameNumber> Inserted = TRange<FFrameNumber>::Intersection(ToTargetRange(*FileSection), TRange<FFrameNumber>(Times.Start, Times.Start + Times.Length));
					if (!Inserted.IsEmpty())
					{
						*Range = TRange<FFrameNumber>::Hull(*Range, Inserted);
					}
				}
			}

			void ApplySectionRanges()
			{
				for (const TPair<UMovieSceneSection*, TRange<FFrameNumber>>& Pair : PendingRanges)
				{
					if (Pair.Key->GetRange() != Pair.Value)
					{
						Pair.Key->SetRange(Pair.Value);
						Messages.Infos.Add(IsRangeMerge()
							? FString::Printf(TEXT("Section %s was grown to hold the imported keys"), *Pair.Key->GetPathName())
							: FString::Printf(TEXT("Section %s was moved and grown to hold the inserted keys"), *Pair.Key->GetPathName()));
					}
				}
			}

			/** The time warp of a section the import creates; sections that already exist keep theirs. */
			void ImportSectionTimeWarp(UMovieSceneSection& Section, const FSectionTarget& Target, const FUSDAnimSection& FileSection)
			{
				if (!FileSection.bHasTimeWarp || !Options.bImportTimeWarps)
				{
					return;
				}
				if (!Target.bCreated)
				{
					Messages.Infos.Add(FString::Printf(TEXT("The time warp of a file section isn't put on %s, which already exists: it would retime its existing keys"), *Section.GetPathName()));
					return;
				}
				FMovieSceneTimeWarpVariant* Variant = Section.GetTimeWarp();
				if (!Variant)
				{
					Warn(FString::Printf(TEXT("%s has no time warp, so the file's isn't imported"), *Section.GetPathName()));
					return;
				}
				SetTimeWarp(Section, *Variant, FileSection.TimeWarp, FileSection.bHasStart ? FileSection.Start : 0);
			}

			/** Sets a time warp the way Sequencer's time warp menu does; curve keys are copied with the other keys. FileOrigin is the file time its key times count from. */
			void SetTimeWarp(UMovieSceneSection& Section, FMovieSceneTimeWarpVariant& Variant, const FUSDAnimTimeWarp& TimeWarp, int32 FileOrigin)
			{
				if (TimeWarp.Type == EUSDAnimTimeWarpType::Unsupported)
				{
					Warn(FString::Printf(TEXT("The file's '%s' time warp can't be recreated"), *TimeWarp.Variant));
					return;
				}
				Section.Modify();
				if (TimeWarp.Type == EUSDAnimTimeWarpType::FixedPlayRate)
				{
					Variant.Set(TimeWarp.FixedPlayRate);
					Section.InvalidateChannelProxy();
					return;
				}

				UClass* GetterClass = TimeWarp.Type == EUSDAnimTimeWarpType::PlayRateCurve ? UMovieScenePlayRateCurve::StaticClass() : UMovieSceneTimeWarpCurve::StaticClass();
				UClass* FileClass = FSoftClassPath(TimeWarp.Variant).TryLoadClass<UMovieSceneTimeWarpGetter>();
				if (FileClass && FileClass->IsChildOf(GetterClass))
				{
					GetterClass = FileClass;
				}
				UObject* GetterOuter = Section.GetTypedOuter<UMovieSceneSequence>();
				UMovieSceneTimeWarpGetter* Getter = NewObject<UMovieSceneTimeWarpGetter>(GetterOuter ? GetterOuter : &Section, GetterClass, NAME_None, RF_Transactional);
				Getter->InitializeDefaults(&Section);
				Variant.Set(Getter);
				Section.InvalidateChannelProxy();

				Getter->SetIsMuted(TimeWarp.bMuted);
				if (UMovieScenePlayRateCurve* PlayRateCurve = Cast<UMovieScenePlayRateCurve>(Getter))
				{
					PlayRateCurve->AnchorMode = ToEngineAnchorMode(TimeWarp.PlayRateAnchorMode);
					PlayRateCurve->PlaybackStartFrame = Times.ToTarget(TimeWarp.PlayRateStartFrame);
				}
				TimeWarpPlans.Add({ Getter, &TimeWarp, &Section, FileOrigin });
			}

			// Control Rig tracks

			/** A rig track of the binding for the file's rig: the same asset at the same position, else a variant of it. */
			UMovieSceneControlRigParameterTrack* FindRigTrack(const FGuid& Binding, const FUSDAnimRigIdentity& Rig, FString& OutDetail)
			{
				TArray<UMovieSceneControlRigParameterTrack*> SameAsset;
				TArray<UMovieSceneControlRigParameterTrack*> SameVariant;
				for (UMovieSceneTrack* Candidate : MovieScene->FindTracks(UMovieSceneControlRigParameterTrack::StaticClass(), Binding))
				{
					UMovieSceneControlRigParameterTrack* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(Candidate);
					const UControlRig* ControlRig = RigTrack ? RigTrack->GetControlRig() : nullptr;
					if (!ControlRig || ControlRig->IsAdditive() != Rig.bLayered)
					{
						continue;
					}
					if (GetRigAsset(*ControlRig) == Rig.Asset)
					{
						SameAsset.Add(RigTrack);
					}
					else if (Rig.VariantGuid.IsValid() && ControlRig->GetAssetReference().GetVariant().Guid == Rig.VariantGuid)
					{
						SameVariant.Add(RigTrack);
					}
				}
				if (SameAsset.IsValidIndex(Rig.TrackIndex) && !UsedTracks.Contains(SameAsset[Rig.TrackIndex]))
				{
					return SameAsset[Rig.TrackIndex];
				}
				for (UMovieSceneControlRigParameterTrack* RigTrack : SameVariant)
				{
					if (!UsedTracks.Contains(RigTrack))
					{
						OutDetail = FString::Printf(TEXT("importing onto variant '%s' of the exported rig '%s'"), *GetRigAsset(*RigTrack->GetControlRig()), *Rig.Asset);
						Warn(FString::Printf(TEXT("Control Rig track: %s"), *OutDetail));
						return RigTrack;
					}
				}
				return nullptr;
			}

			void ImportControlRigTrack(const FFileRef& Ref)
			{
				if (SkipTrackOutsideSourceRange(Ref))
				{
					return;
				}
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				FComponentTarget& ComponentTarget = GetComponentTarget(Ref);
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				FString Detail;
				EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;
				UMovieSceneControlRigParameterTrack* Track = FindRigTrack(ComponentTarget.Binding, FileTrack.Rig, Detail);
				if (!Track)
				{
					// The creation path can hand back a track that was already there
					Track = CreateRigTrack(ComponentTarget.Binding, FileTrack.Rig, Status, Detail);
					TrackTarget.bCreated = Track != nullptr && Status == EUSDAnimMatchStatus::WillCreate;
				}
				TrackTarget.EntryIndex = AddEntry(2, TrackLabel(FileTrack), Status, Detail);
				if (!Track)
				{
					if (Status == EUSDAnimMatchStatus::Missing)
					{
						Warn(FString::Printf(TEXT("%s of '%s' isn't imported: %s"), *TrackLabel(FileTrack), *GetFileComponent(Ref).Name, *Detail));
					}
					else if (Status == EUSDAnimMatchStatus::WillCreate)
					{
						CaptureAnchorStart(Ref);
					}
					return;
				}
				UsedTracks.Add(Track);
				TrackTarget.Track = Track;
				TrackTarget.ControlRig = Track->GetControlRig();
				if (!bPreview)
				{
					Track->Modify();
					if (TrackTarget.bCreated)
					{
						Track->SetEvalDisabled(FileTrack.bEvalDisabled);
						Track->SetPriorityOrder(FileTrack.PriorityOrder);
						for (UMovieSceneSection* Section : Track->GetAllSections())
						{
							CreatedSections.Add(Section);
						}
					}
				}

				ResolveControls(Ref);
				CaptureAnchorStart(Ref);
				TrackTarget.Sections.SetNum(FileTrack.Sections.Num());
				for (int32 SectionIndex = 0; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
				{
					AddSectionEntry(Ref, SectionIndex);
					AddControlEntries(Ref, SectionIndex);
					QueueConstraints(Ref, SectionIndex);
				}
			}

			/** Finds or creates the target section of each file section of a rig track that goes into an anim layer, or of each one that doesn't, and plans its keys. */
			void ImportControlRigSections(const FFileRef& Ref, bool bLayerSections)
			{
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				UMovieSceneControlRigParameterTrack* Track = Cast<UMovieSceneControlRigParameterTrack>(TrackTarget.Track);
				if (!Track)
				{
					return;
				}
				for (int32 SectionIndex = 0; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
				{
					const FUSDAnimSection& FileSection = FileTrack.Sections[SectionIndex];
					FSectionTarget& SectionTarget = TrackTarget.Sections[SectionIndex];
					if (SectionTarget.bToLayer != bLayerSections || SectionTarget.bOutsideSourceRange)
					{
						continue;
					}
					MatchUnlayeredSection(TrackTarget, SectionTarget, FileSection);
					UMovieSceneControlRigParameterSection* Section = Cast<UMovieSceneControlRigParameterSection>(SectionTarget.Section);
					if (!Section || bPreview)
					{
						continue;
					}

					if (SectionTarget.bCreated)
					{
						ApplyCreatedSection(*Track, *Section, FileSection, SectionTarget.bLayered);
						if (FileSection.bHasTransformMask)
						{
							Section->SetTransformMask(FMovieSceneTransformMask(static_cast<EMovieSceneTransformChannel>(FileSection.TransformMask)));
						}
					}
					else
					{
						MarkInsertSection(*Section, &FileSection);
						if (FileSection.bHasTransformMask)
						{
							const EMovieSceneTransformChannel Combined = Section->GetTransformMask().GetChannels() | static_cast<EMovieSceneTransformChannel>(FileSection.TransformMask);
							Section->SetTransformMask(FMovieSceneTransformMask(Combined));
						}
					}
					SectionsToReconstruct.Add(Section);
					ImportSectionTimeWarp(*Section, SectionTarget, FileSection);
					SectionKeysPlans.Add({ FFileRef{ Ref.Character, Ref.Component, Ref.Track, SectionIndex }, Section, SectionTarget.bCreated });
				}
				if (!bLayerSections)
				{
					ImportSpaces(Ref);
				}
			}

			UMovieSceneControlRigParameterTrack* CreateRigTrack(const FGuid& Binding, const FUSDAnimRigIdentity& Rig, EUSDAnimMatchStatus& OutStatus, FString& OutDetail)
			{
				OutStatus = EUSDAnimMatchStatus::Missing;
				if (!Options.bCreateMissingData)
				{
					OutDetail = TEXT("the binding has no track of this rig, and creating missing data is off");
					return nullptr;
				}
				const FControlRigAssetStrongReference Reference = FControlRigAssetSoftReference(FSoftObjectPath(Rig.Asset)).LoadStrongReference();
				if (!Reference.IsValid() || !Reference.GetRigClass())
				{
					OutDetail = FString::Printf(TEXT("the rig '%s' couldn't be loaded"), *Rig.Asset);
					return nullptr;
				}
				OutStatus = EUSDAnimMatchStatus::WillCreate;
				if (bPreview)
				{
					return nullptr;
				}

				TSet<UMovieSceneTrack*> Existing;
				for (UMovieSceneTrack* Candidate : MovieScene->FindTracks(UMovieSceneControlRigParameterTrack::StaticClass(), Binding))
				{
					Existing.Add(Candidate);
				}
				UMovieSceneControlRigParameterTrack* Track = Cast<UMovieSceneControlRigParameterTrack>(UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrackFromReference(
					World, Request.Sequence, Reference, FMovieSceneBindingProxy(Binding, Request.Sequence), Rig.bLayered));
				if (Track && UsedTracks.Contains(Track))
				{
					// The found track of this rig is taken by another file track, so add another one
					Track = UControlRigSequencerEditorLibrary::AddControlRigToBinding(Request.Sequence, Reference, Binding, nullptr, Rig.bLayered, nullptr);
				}
				if (!Track || !Track->GetControlRig() || UsedTracks.Contains(Track))
				{
					OutStatus = EUSDAnimMatchStatus::Missing;
					OutDetail = FString::Printf(TEXT("a track of the rig '%s' couldn't be created"), *Rig.Asset);
					return nullptr;
				}
				if (Existing.Contains(Track))
				{
					OutStatus = EUSDAnimMatchStatus::Matched;
					OutDetail = TEXT("the track's layered setting differs from the file's");
					Warn(FString::Printf(TEXT("Importing onto the existing track of '%s', whose layered setting differs from the file's"), *Rig.Asset));
					return Track;
				}
				return Track;
			}

			/** Resolves the file controls of a rig track's sections in the source range onto its rig, and decides which ones are keyed from baked data. */
			void ResolveControls(const FFileRef& Ref)
			{
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				UControlRig* ControlRig = TrackTarget.ControlRig;
				const URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
				const FUSDAnimBakedRig* BakedRig = GetFileComponent(Ref).BakedRigs.FindByPredicate([&Ref](const FUSDAnimBakedRig& Candidate)
				{
					return Candidate.TrackIndex == Ref.Track;
				});

				bool bSameControls = false;
				if (ControlRig && Hierarchy)
				{
					int32 ControlCount = 0;
					bSameControls = !FileTrack.Rig.ControlsHash.IsEmpty() && ComputeControlsHash(*Hierarchy, ControlCount) == FileTrack.Rig.ControlsHash;
					if (!bSameControls)
					{
						Warn(FString::Printf(TEXT("'%s' has different controls than the exported rig (newer or older), so its controls are matched by name and through its renames"), *GetRigAsset(*ControlRig)));
					}
				}
				const TMap<FName, FName> Renamed = Hierarchy && !bSameControls ? GetRenamedElements(*Hierarchy, ERigElementType::Control) : TMap<FName, FName>();

				TArray<FName> Filter = Options.ControlFilter;
				if (Options.bOnlySelectedControls && ControlRig)
				{
					Filter.Append(ControlRig->CurrentControlSelection());
					if (Filter.IsEmpty())
					{
						Warn(FString::Printf(TEXT("Only Selected Controls is on and '%s' has no controls selected, so none of its controls are imported"), *GetRigAsset(*ControlRig)));
					}
				}
				// With Only Selected Controls the filter applies even when empty, so a rig with nothing selected imports none of its controls
				const bool bFiltered = !Filter.IsEmpty() || Options.bOnlySelectedControls;

				int32 FileOrder = 0;
				for (int32 SectionIndex = 0; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
				{
					if (!IsInSourceRange(FileTrack.Sections[SectionIndex]))
					{
						continue;
					}
					for (const FUSDAnimControl& FileControl : FileTrack.Sections[SectionIndex].Controls)
					{
						if (TrackTarget.Controls.Contains(FileControl.Name))
						{
							continue;
						}
						FControlTarget& Target = TrackTarget.Controls.Add(FileControl.Name);
						Target.FirstSectionIndex = SectionIndex;
						Target.FileOrder = FileOrder++;
						if (!ControlRig || !Hierarchy)
						{
							Target.Status = bPreview ? EUSDAnimMatchStatus::WillCreate : EUSDAnimMatchStatus::Missing;
							continue;
						}

						const FRigControlElement* Element = nullptr;
						if (const FName* MappedName = Options.ControlNameMap.Find(FName(*FileControl.Name)))
						{
							// A mapped control goes only to its map target
							Element = ControlRig->FindControl(*MappedName);
							if (!Element)
							{
								Target.Status = EUSDAnimMatchStatus::Missing;
								Target.Detail = FString::Printf(TEXT("mapped to %s, which isn't on the rig"), *MappedName->ToString());
								Warn(FString::Printf(TEXT("Control '%s' is mapped to '%s', which isn't on '%s'; its channels, spaces and constraints are skipped"),
									*FileControl.Name, *MappedName->ToString(), *GetRigAsset(*ControlRig)));
								continue;
							}
							Target.bMapped = true;
							Target.Status = EUSDAnimMatchStatus::Mapped;
							Target.Detail = FString::Printf(TEXT("mapped %s -> %s"), *FileControl.Name, *Element->GetName());
							Messages.Infos.Add(FString::Printf(TEXT("Control %s"), *Target.Detail));
						}
						else
						{
							Element = ControlRig->FindControl(FName(*FileControl.Name));
							if (!Element && !bSameControls)
							{
								const FName NewName = FollowRenames(*Hierarchy, ERigElementType::Control, FName(*FileControl.Name), Renamed);
								Element = NewName.IsNone() ? nullptr : ControlRig->FindControl(NewName);
								if (Element)
								{
									Target.Status = EUSDAnimMatchStatus::Renamed;
									Target.Detail = FString::Printf(TEXT("renamed %s -> %s"), *FileControl.Name, *Element->GetName());
									Messages.Infos.Add(FString::Printf(TEXT("Control %s"), *Target.Detail));
								}
							}
						}
						if (!Element)
						{
							Target.Status = EUSDAnimMatchStatus::Missing;
							Target.Detail = TEXT("not on the rig");
							Warn(FString::Printf(TEXT("Control '%s' is not on '%s'; its channels, spaces and constraints are skipped"), *FileControl.Name, *GetRigAsset(*ControlRig)));
							continue;
						}

						const FControlSettingsTopology& Settings = Hierarchy->GetControlSettingsTopology(Element);
						Target.Name = Element->GetFName();
						Target.Type = Settings.ControlType;
						Target.bEnum = Settings.ControlEnum != nullptr;
						// A mapped control is filtered by its target name only
						const bool bInFilter = Filter.Contains(Target.Name) || (!Target.bMapped && Filter.Contains(FName(*FileControl.Name)));
						if (bFiltered && !bInFilter)
						{
							Target.Status = EUSDAnimMatchStatus::Skipped;
							Target.Detail = TEXT("not in the control filter or selection");
							continue;
						}
						Target.Baked = BakedRig ? BakedRig->Controls.FindByPredicate([&FileControl](const FUSDAnimBakedControl& Candidate)
						{
							return Candidate.Name == FileControl.Name;
						}) : nullptr;

						if (Target.Type != FileControl.ControlType)
						{
							const FString Types = FString::Printf(TEXT("%s on the rig, %s in the file"),
								*StaticEnum<ERigControlType>()->GetNameStringByValue(static_cast<int64>(Target.Type)),
								*StaticEnum<ERigControlType>()->GetNameStringByValue(static_cast<int64>(FileControl.ControlType)));
							Target.Status = EUSDAnimMatchStatus::TypeMismatch;
							Target.Detail = Target.bMapped ? FString::Printf(TEXT("mapped %s -> %s; %s"), *FileControl.Name, *Target.Name.ToString(), *Types) : Types;
							Warn(FString::Printf(TEXT("Control '%s' is %s"), *FileControl.Name, *Types));
							if (IsTransformControl(Target.Type) && IsTransformControl(FileControl.ControlType))
							{
								UseBaked(BakedRig, Target, TEXT("its type differs"));
							}
						}
						if (Options.bPreferBakedTransforms)
						{
							UseBaked(BakedRig, Target, TEXT("baked data is preferred"));
						}
					}
				}
				ResolveTargetConflicts(TrackTarget);

				// Rotation orders of the file controls that keep their rig control
				for (int32 SectionIndex = 0; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
				{
					for (const FUSDAnimControl& FileControl : FileTrack.Sections[SectionIndex].Controls)
					{
						FControlTarget* Target = TrackTarget.Controls.Find(FileControl.Name);
						if (Target && Target->IsImported() && Target->FirstSectionIndex == SectionIndex)
						{
							ImportRotationOrder(Ref, FileControl, *Target, BakedRig);
						}
					}
				}
			}

			/** Appends Detail to a report entry's detail. */
			void AppendEntryDetail(int32 EntryIndex, const FString& Detail)
			{
				if (Result.Match.Entries.IsValidIndex(EntryIndex))
				{
					FString& EntryDetail = Result.Match.Entries[EntryIndex].Detail;
					EntryDetail = EntryDetail.IsEmpty() ? Detail : FString::Printf(TEXT("%s; %s"), *EntryDetail, *Detail);
				}
			}

			/** Imports a rig track without the relative anchor's move, with a warning and the reason in its report entry. */
			void SetTrackNotRelative(FTrackTarget& TrackTarget, const FString& Label, const FString& Reason)
			{
				TrackTarget.AnchorMove.Reset();
				TrackTarget.AnchorDetail = FString::Printf(TEXT("not relative: %s"), *Reason);
				Warn(FString::Printf(TEXT("%s isn't imported relative to its anchor: %s"), *Label, *Reason));
			}

			/**
			 * Relative anchor: picks the track's anchor, reads its rig-space pose at the import frame before the import changes anything, and sets the
			 * move from its baked pose at the first imported frame to that pose.
			 */
			void CaptureAnchorStart(const FFileRef& Ref)
			{
				if (Options.RelativeAnchor.IsNone() && !Options.bRelativeToSelectedControl)
				{
					return;
				}
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				const FString Label = FString::Printf(TEXT("%s of '%s'"), *TrackLabel(GetFileTrack(Ref)), *GetFileComponent(Ref).Name);
				UControlRig* ControlRig = TrackTarget.ControlRig;
				URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
				if (TrackTarget.bCreated || !Hierarchy)
				{
					SetTrackNotRelative(TrackTarget, Label, TEXT("the import creates the track, so there is no pose to start from"));
					return;
				}
				if (ControlRig->IsAdditive())
				{
					SetTrackNotRelative(TrackTarget, Label, TEXT("the rig is layered"));
					return;
				}
				const FName AnchorName = Options.bRelativeToSelectedControl ? FControlRigWorldPoseController::FindRelativeAnchor({ ControlRig }).ControlName : Options.RelativeAnchor;
				if (AnchorName.IsNone())
				{
					SetTrackNotRelative(TrackTarget, Label, TEXT("no control is selected"));
					return;
				}
				const FRigControlElement* AnchorElement = ControlRig->FindControl(AnchorName);
				if (!AnchorElement)
				{
					SetTrackNotRelative(TrackTarget, Label, FString::Printf(TEXT("the rig has no control '%s'"), *AnchorName.ToString()));
					return;
				}
				if (!IsTransformControl(Hierarchy->GetControlSettingsTopology(AnchorElement).ControlType))
				{
					SetTrackNotRelative(TrackTarget, Label, FString::Printf(TEXT("'%s' has no transform"), *AnchorName.ToString()));
					return;
				}
				const FRigElementKey AnchorKey = AnchorElement->GetKey();

				// The file control that goes onto the anchor (the imported one first), else the file control of its name
				const FString* FileAnchorName = nullptr;
				bool bFileAnchorImported = false;
				for (const TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					if (Pair.Value.Name == AnchorName && (!FileAnchorName || (Pair.Value.IsImported() && !bFileAnchorImported)))
					{
						FileAnchorName = &Pair.Key;
						bFileAnchorImported = Pair.Value.IsImported();
					}
				}
				const FString BakedName = FileAnchorName ? *FileAnchorName : AnchorName.ToString();
				const FUSDAnimBakedRig* BakedRig = GetFileComponent(Ref).BakedRigs.FindByPredicate([&Ref](const FUSDAnimBakedRig& Candidate)
				{
					return Candidate.TrackIndex == Ref.Track;
				});
				const FUSDAnimBakedControl* Baked = BakedRig ? BakedRig->Controls.FindByPredicate([&BakedName](const FUSDAnimBakedControl& Candidate)
				{
					return Candidate.Name == BakedName;
				}) : nullptr;
				const TArray<int32> Samples = GetKeptSamples();
				if (!Baked || Baked->WorldTransforms.IsEmpty() || Samples.IsEmpty())
				{
					SetTrackNotRelative(TrackTarget, Label, FString::Printf(TEXT("the file has no baked transform for '%s'"), *AnchorName.ToString()));
					return;
				}
				if (BakedRig->ComponentTransforms.IsEmpty())
				{
					SetTrackNotRelative(TrackTarget, Label, TEXT("the file has no component transforms for its rig"));
					return;
				}
				const int32 Sample = Samples[0];
				const int32 SampleTicks = File.Header.GetBakeTime(Sample).RoundToFrame().Value;
				if (SampleTicks != Times.FileStart)
				{
					const int32 Frame = FFrameRate::TransformTime(FFrameTime(SampleTicks), File.Header.TickResolution, File.Header.DisplayRate).RoundToFrame().Value;
					Messages.Infos.Add(FString::Printf(TEXT("The relative anchor's file pose is from frame %d, the first baked frame of the import"), Frame));
				}
				const FTransform FileRigSpace = Baked->WorldTransforms[FMath::Clamp(Sample, 0, Baked->WorldTransforms.Num() - 1)].GetRelativeTransform(BakedRig->GetComponentTransform(Sample));

				// The rig at the import frame, evaluated as the export's bake loop evaluates it
				Evaluator->EvaluateAtTick(FFrameTime(Times.Start));
				ControlRig->SetDeltaTime(0.0f);
				ControlRig->Evaluate_AnyThread();
				const FTransform TargetAnchor = Hierarchy->GetGlobalTransform(AnchorKey);
				// The file's pose, split with the target anchor's scale signs
				const FTransform FileAnchor = SplitWithScaleSigns(FileRigSpace.ToMatrixWithScale(), TargetAnchor.GetScale3D());
				TrackTarget.OffsetGlobalsAtStart.Reset();
				for (const FRigControlElement* Control : Hierarchy->GetControlElements())
				{
					TrackTarget.OffsetGlobalsAtStart.Add(Control->GetFName(), Hierarchy->GetGlobalControlOffsetTransform(Control->GetKey(), false));
				}

				const FTransform FileRigid(FileAnchor.GetRotation(), FileAnchor.GetLocation());
				const FTransform TargetRigid(TargetAnchor.GetRotation(), TargetAnchor.GetLocation());
				const FTransform Move = FileRigid.Inverse() * TargetRigid;
				FQuat Turn = Move.GetRotation();
				if (Turn.W < 0.0)
				{
					Turn = FQuat(-Turn.X, -Turn.Y, -Turn.Z, -Turn.W);
				}
				const double Distance = Move.GetLocation().Size();
				const double Degrees = FMath::RadiansToDegrees(Turn.GetAngle());
				if (Distance <= 1.e-4 && Degrees <= 1.e-4)
				{
					TrackTarget.AnchorDetail = FString::Printf(TEXT("relative to %s: no move"), *AnchorName.ToString());
					return;
				}
				TrackTarget.AnchorMove = Move;
				TrackTarget.AnchorDetail = FString::Printf(TEXT("relative to %s: moved %.1f cm, turned %.1f degrees"), *AnchorName.ToString(), Distance, Degrees);
			}

			/** Gives each rig control at most one file control: a mapped one, else the first in file order; the others are skipped. */
			void ResolveTargetConflicts(FTrackTarget& TrackTarget)
			{
				TMap<FName, TPair<FString, const FControlTarget*>> Winners;
				for (const TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					const FControlTarget& Target = Pair.Value;
					if (!Target.IsImported())
					{
						continue;
					}
					const TPair<FString, const FControlTarget*>* Winner = Winners.Find(Target.Name);
					const bool bWins = !Winner || (Target.bMapped != Winner->Value->bMapped ? Target.bMapped : Target.FileOrder < Winner->Value->FileOrder);
					if (bWins)
					{
						Winners.Add(Target.Name, TPair<FString, const FControlTarget*>(Pair.Key, &Target));
					}
				}
				for (TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					FControlTarget& Target = Pair.Value;
					const TPair<FString, const FControlTarget*>* Winner = Target.IsImported() ? Winners.Find(Target.Name) : nullptr;
					if (!Winner || Winner->Value == &Target)
					{
						continue;
					}
					Target.Status = EUSDAnimMatchStatus::Skipped;
					Target.bUseBaked = false;
					Target.Detail = FString::Printf(TEXT("control %s takes file control %s"), *Target.Name.ToString(), *Winner->Key);
					Warn(FString::Printf(TEXT("File control '%s' resolves to '%s', which file control '%s' takes; it's skipped"), *Pair.Key, *Target.Name.ToString(), *Winner->Key));
				}
			}

			/** Notes each control name map entry for a control that no Control Rig track of the file has. */
			void NoteUnusedMapEntries()
			{
				for (const TPair<FName, FName>& Entry : Options.ControlNameMap)
				{
					bool bInFile = false;
					for (const FUSDAnimCharacter& Character : File.Characters)
					{
						for (const FUSDAnimComponent& Component : Character.Components)
						{
							for (const FUSDAnimTrack& Track : Component.Tracks)
							{
								for (const FUSDAnimSection& Section : Track.Sections)
								{
									bInFile |= Track.Kind == EUSDAnimTrackKind::ControlRig && Section.Controls.ContainsByPredicate([&Entry](const FUSDAnimControl& Control)
									{
										return FName(*Control.Name) == Entry.Key;
									});
								}
							}
						}
					}
					if (!bInFile)
					{
						Messages.Infos.Add(FString::Printf(TEXT("Control name map entry '%s' -> '%s' is ignored: the file has no control '%s'"),
							*Entry.Key.ToString(), *Entry.Value.ToString(), *Entry.Key.ToString()));
					}
				}
			}

			/** What a control lacks to be keyed from baked data; empty when it can be. */
			FString GetMissingBakedData(const FUSDAnimBakedRig* BakedRig, const FControlTarget& Target) const
			{
				if (!Target.Baked)
				{
					return TEXT("the file has no baked data for it");
				}
				if (IsTransformControl(Target.Type))
				{
					if (!IsTransformControl(Target.Baked->ControlType) || Target.Baked->WorldTransforms.IsEmpty())
					{
						return TEXT("its baked data isn't a transform");
					}
					if (!BakedRig || BakedRig->ComponentTransforms.IsEmpty())
					{
						return TEXT("the file has no component transforms for its rig (export it again)");
					}
					if (!bLibrarySequencer)
					{
						return TEXT("keying baked transforms needs the sequence open in Sequencer");
					}
					return FString();
				}
				if (Target.Baked->ControlType != Target.Type || Target.Baked->Values.IsEmpty())
				{
					return TEXT("its baked values don't match the control's type");
				}
				return FString();
			}

			/** Keys a control from its baked data when the file has it and the fallback can run; returns false otherwise. */
			bool UseBaked(const FUSDAnimBakedRig* BakedRig, FControlTarget& Target, const FString& Reason)
			{
				Target.BakeReasons.AddUnique(Reason);
				if (Target.bUseBaked)
				{
					return true;
				}
				const FString Missing = GetMissingBakedData(BakedRig, Target);
				if (!Missing.IsEmpty())
				{
					Warn(FString::Printf(TEXT("Control '%s' should be keyed from its baked data (%s), but %s; its keys are imported as they are"), *Target.Name.ToString(), *Reason, *Missing));
					return false;
				}
				Target.bUseBaked = true;
				return true;
			}

			/** Keys a control from its baked data to blend; without it, the control isn't imported and keeps the target's keys. */
			void BlendFromBaked(const FUSDAnimBakedRig* BakedRig, FControlTarget& Target, const FString& Reason)
			{
				Target.BakeReasons.AddUnique(Reason);
				if (Target.bUseBaked)
				{
					return;
				}
				const FString Missing = GetMissingBakedData(BakedRig, Target);
				if (Missing.IsEmpty())
				{
					Target.bUseBaked = true;
					return;
				}
				Target.Status = EUSDAnimMatchStatus::Skipped;
				Target.Detail = TEXT("can't blend: no baked data");
				Warn(FString::Printf(TEXT("Control '%s' can't blend (%s) and %s; it keeps the target's keys"), *Target.Name.ToString(), *Reason, *Missing));
			}

			/** As BlendFromBaked, for the component of the Transform track at Ref. */
			void BlendComponentFromBaked(const FFileRef& Ref, const FString& Reason)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				if (TrackTarget.bUseBaked || TrackTarget.bBlendSkipped)
				{
					return;
				}
				if (TrackTarget.BakedTransforms && !TrackTarget.BakedTransforms->IsEmpty())
				{
					TrackTarget.bUseBaked = true;
					TrackTarget.BlendReason = Reason;
					return;
				}
				TrackTarget.bBlendSkipped = true;
				// Its existing sections keep their range and mask
				for (const FSectionTarget& SectionTarget : TrackTarget.Sections)
				{
					if (!SectionTarget.Section || SectionTarget.bCreated)
					{
						continue;
					}
					PendingRanges.Remove(SectionTarget.Section);
					UMovieScene3DTransformSection* TransformSection = Cast<UMovieScene3DTransformSection>(SectionTarget.Section);
					if (const FMovieSceneTransformMask* MaskBefore = TransformMasksBefore.Find(TransformSection))
					{
						TransformSection->SetMask(*MaskBefore);
					}
				}
				SetEntryStatus(TrackTarget.EntryIndex, EUSDAnimMatchStatus::Skipped, TEXT("can't blend: no baked data"));
				Warn(FString::Printf(TEXT("%s of '%s' can't blend (%s) and the file has no baked transforms for it; it keeps the target's keys"),
					*TrackLabel(GetFileTrack(Ref)), *GetFileComponent(Ref).Name, *Reason));
			}

			/** In a blending merge, the track's first section already exists, so it keeps the target's spaces and constraints. */
			bool KeepsTargetStructure(const FTrackTarget& TrackTarget) const
			{
				if (!IsBlendingMerge() || !TrackTarget.Track)
				{
					return false;
				}
				const TArray<UMovieSceneSection*>& Sections = TrackTarget.Track->GetAllSections();
				return !Sections.IsEmpty() && !CreatedSections.Contains(Sections[0]);
			}

			/** Whether a file space channel is in a space other than Parent at the first imported frame or at a key in the range. */
			bool HasFileSpaceInRange(const FUSDAnimSpaceChannel& Channel) const
			{
				if (EvaluateFileSpace(Channel, Times.FileStart).Type != EUSDAnimSpaceType::Parent)
				{
					return true;
				}
				for (int32 Index = 0; Index < Channel.Times.Num() && Index < Channel.Values.Num(); ++Index)
				{
					if (Times.IsInRange(Channel.Times[Index]) && Channel.Values[Index].Type != EUSDAnimSpaceType::Parent)
					{
						return true;
					}
				}
				return false;
			}

			/** Whether the section's space channel for the control is in a space other than Parent at T or at a key in [T, T + D). */
			bool HasTargetSpaceInRange(UMovieSceneControlRigParameterSection& Section, FName ControlName) const
			{
				return HasTargetSpaceInRange(Section, ControlName, [](const FMovieSceneControlRigSpaceBaseKey& Key)
				{
					return Key.SpaceType != EMovieSceneControlRigSpaceType::Parent;
				});
			}

			/** Whether the section's space channel for the control is in a space IsSpace accepts at T or at a key in [T, T + D). */
			bool HasTargetSpaceInRange(UMovieSceneControlRigParameterSection& Section, FName ControlName, TFunctionRef<bool(const FMovieSceneControlRigSpaceBaseKey&)> IsSpace) const
			{
				const FSpaceControlNameAndChannel* Space = Section.GetSpaceChannel(ControlName);
				if (!Space)
				{
					return false;
				}
				FMovieSceneControlRigSpaceBaseKey AtStart;
				if (Space->SpaceCurve.Evaluate(FFrameTime(Times.Start), AtStart) && IsSpace(AtStart))
				{
					return true;
				}
				const TMovieSceneChannelData<const FMovieSceneControlRigSpaceBaseKey> Data = Space->SpaceCurve.GetData();
				const TArrayView<const FFrameNumber> KeyTimes = Data.GetTimes();
				const TArrayView<const FMovieSceneControlRigSpaceBaseKey> Keys = Data.GetValues();
				const FFrameNumber End = Times.Start + Times.Length;
				for (int32 Index = 0; Index < KeyTimes.Num() && Index < Keys.Num(); ++Index)
				{
					if (KeyTimes[Index] >= Times.Start && KeyTimes[Index] < End && IsSpace(Keys[Index]))
					{
						return true;
					}
				}
				return false;
			}

			/** Whether a file constraint is active at the first imported frame or at a key in the range. */
			bool IsActiveInSourceRange(const FUSDAnimChannel& Active) const
			{
				for (int32 Index = 0; Index < Active.Times.Num() && Index < Active.Values.Num(); ++Index)
				{
					if (Times.IsInRange(Active.Times[Index]) && Active.Values[Index] != 0.0)
					{
						return true;
					}
				}
				// Read as Sequencer reads a constraint: inactive before its first key
				FMovieSceneConstraintChannel Channel;
				CopyToChannel(Active, Channel);
				bool bActive = false;
				return Channel.Evaluate(FFrameTime(Times.FileStart), bActive) && bActive;
			}

			/** Whether a file component's Transform keys go into an existing section. */
			bool HasExistingTransformSection(int32 CharacterIndex, int32 ComponentIndex) const
			{
				if (!Targets.IsValidIndex(CharacterIndex) || !Targets[CharacterIndex].Components.IsValidIndex(ComponentIndex))
				{
					return false;
				}
				const FComponentTarget& ComponentTarget = Targets[CharacterIndex].Components[ComponentIndex];
				const FUSDAnimComponent& FileComponent = File.Characters[CharacterIndex].Components[ComponentIndex];
				for (int32 TrackIndex = 0; TrackIndex < FileComponent.Tracks.Num() && TrackIndex < ComponentTarget.Tracks.Num(); ++TrackIndex)
				{
					if (FileComponent.Tracks[TrackIndex].Kind != EUSDAnimTrackKind::Transform)
					{
						continue;
					}
					for (const FSectionTarget& SectionTarget : ComponentTarget.Tracks[TrackIndex].Sections)
					{
						if (SectionTarget.Section && !SectionTarget.bCreated)
						{
							return true;
						}
					}
				}
				return false;
			}

			/** A blending merge keeps the attach sections of components whose Transform keys go into existing sections, and blends them from baked data. */
			void KeepTargetAttachments()
			{
				if (!IsBlendingMerge())
				{
					return;
				}
				for (FAttachTarget& AttachTarget : AttachQueue)
				{
					const FFileRef& Ref = AttachTarget.Ref;
					if (!HasExistingTransformSection(Ref.Character, Ref.Component))
					{
						continue;
					}
					AttachTarget.bKept = true;
					SetEntryStatus(AttachTarget.EntryIndex, EUSDAnimMatchStatus::Skipped, TEXT("kept: the merge blends"));
					const FUSDAnimSection& FileSection = GetFileTrack(Ref).Sections[Ref.Section];
					const bool bInRange = (!FileSection.bHasStart || FileSection.Start < Times.FileStart + Times.FileLength) && (!FileSection.bHasEnd || FileSection.End > Times.FileStart);
					const int32 TransformTrack = GetFileComponent(Ref).Tracks.IndexOfByPredicate([](const FUSDAnimTrack& Track)
					{
						return Track.Kind == EUSDAnimTrackKind::Transform;
					});
					if (bInRange && TransformTrack != INDEX_NONE)
					{
						BlendComponentFromBaked(FFileRef{ Ref.Character, Ref.Component, TransformTrack }, TEXT("its attach section in the file can't blend"));
					}
				}
				// An Attach track that only kept sections would go on isn't created
				TMap<const FTrackTarget*, bool> TracksImported;
				for (const FAttachTarget& AttachTarget : AttachQueue)
				{
					TracksImported.FindOrAdd(&GetTrackTarget(AttachTarget.Ref)) |= !AttachTarget.bKept;
				}
				for (const TPair<const FTrackTarget*, bool>& Pair : TracksImported)
				{
					if (!Pair.Value && !Pair.Key->Track)
					{
						SetEntryStatus(Pair.Key->EntryIndex, EUSDAnimMatchStatus::Skipped, TEXT("kept: the merge blends"));
					}
				}
			}

			/**
			 * A blending merge keeps the target's spaces: the file's are left out, and a control that the file or the target has in a space other than
			 * Parent in the range blends from baked data.
			 */
			void KeepTargetSpaces(const FFileRef& Ref, const FUSDAnimBakedRig* BakedRig)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				for (const FUSDAnimControl& FileControl : GetFileTrack(Ref).Sections[0].Controls)
				{
					const FUSDAnimSpaceChannel& FileSpace = FileControl.SpaceChannel;
					const bool bHasSpaces = !FileSpace.Times.IsEmpty() || (FileSpace.bHasDefaultValue && FileSpace.DefaultValue.Type != EUSDAnimSpaceType::Parent);
					if (!FileControl.bHasSpaceChannel || !bHasSpaces)
					{
						continue;
					}
					AddEntry(4, FString::Printf(TEXT("Spaces of %s"), *FileControl.Name), EUSDAnimMatchStatus::Skipped, TEXT("kept: the merge blends"));
					FControlTarget* Target = TrackTarget.Controls.Find(FileControl.Name);
					if (Target && Target->IsImported() && IsTransformControl(Target->Type) && HasFileSpaceInRange(FileSpace))
					{
						BlendFromBaked(BakedRig, *Target, TEXT("its spaces in the file can't blend"));
					}
				}
				UMovieSceneControlRigParameterSection* FirstSection = Cast<UMovieSceneControlRigParameterSection>(TrackTarget.Track->GetAllSections()[0]);
				if (!FirstSection)
				{
					return;
				}
				for (TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					FControlTarget& Target = Pair.Value;
					if (Target.IsImported() && IsTransformControl(Target.Type) && HasTargetSpaceInRange(*FirstSection, Target.Name))
					{
						BlendFromBaked(BakedRig, Target, TEXT("its spaces in the target can't blend"));
					}
				}
			}

			/**
			 * Gives a control on a track the import created the file's rotation order when they differ. A control on an existing track keeps its
			 * order, and is keyed from baked data when the orders differ, as is one whose order can't be set.
			 */
			void ImportRotationOrder(const FFileRef& Ref, const FUSDAnimControl& FileControl, FControlTarget& Target, const FUSDAnimBakedRig* BakedRig)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				UMovieSceneControlRigParameterTrack* Track = Cast<UMovieSceneControlRigParameterTrack>(TrackTarget.Track);
				if (!Track || !HasRotation(Target.Type) || Target.bUseBaked)
				{
					return;
				}
				const TOptional<EEulerRotationOrder> FileAuthored = FileControl.bHasAuthoredRotationOrder ? TOptional<EEulerRotationOrder>(FileControl.AuthoredRotationOrder) : TOptional<EEulerRotationOrder>();
				const TOptional<EEulerRotationOrder> FileOrder = FileControl.bHasRotationOrderOverride ? TOptional<EEulerRotationOrder>(FileControl.RotationOrderOverride) : FileAuthored;
				const auto GetTargetOrder = [Track, &Target]()
				{
					const TOptional<EEulerRotationOrder> Override = Track->GetControlRotationOrderOverride(Target.Name);
					return Override.IsSet() ? Override : Track->GetControlRotationOrderAssetDefault(Target.Name);
				};
				if (OrderOrDefault(FileOrder) == OrderOrDefault(GetTargetOrder()))
				{
					return;
				}

				const bool bCanApply = Options.bApplyRotationOrders && TrackTarget.bCreated && TrackTarget.ControlRig && !TrackTarget.ControlRig->IsAdditive() && bLibrarySequencer;
				const FString OrderName = StaticEnum<EEulerRotationOrder>()->GetNameStringByValue(static_cast<int64>(OrderOrDefault(FileOrder)));
				if (bCanApply && bPreview)
				{
					Target.Detail = FString::Printf(TEXT("rotation order set to %s"), *OrderName);
					return;
				}
				if (bCanApply)
				{
					// The library's path as it is: the created track converts the control's keys in its sections to the new order
					const TOptional<EEulerRotationOrder> TargetAuthored = Track->GetControlRotationOrderAssetDefault(Target.Name);
					if (!FileControl.bHasRotationOrderOverride && OrderOrDefault(FileAuthored) == OrderOrDefault(TargetAuthored))
					{
						UControlRigSequencerEditorLibrary::ClearControlRigRotationOrderOverride(Request.Sequence, TrackTarget.ControlRig, Target.Name);
					}
					else
					{
						UControlRigSequencerEditorLibrary::SetControlRigRotationOrderOverride(Request.Sequence, TrackTarget.ControlRig, Target.Name, OrderOrDefault(FileOrder));
					}
					if (OrderOrDefault(FileOrder) == OrderOrDefault(GetTargetOrder()))
					{
						Target.Detail = FString::Printf(TEXT("rotation order set to %s"), *OrderName);
						return;
					}
				}
				UseBaked(BakedRig, Target, TrackTarget.bCreated ? TEXT("its rotation order differs from the file's")
					: TEXT("its rotation order differs from the file's, and controls on existing tracks keep theirs"));
			}

			/**
			 * Creates the space channels of the file track's first section, with every space their keys use, on the track's first section, the
			 * only one Sequencer adds space channels to. Spaces of the file's other sections aren't imported.
			 */
			void ImportSpaces(const FFileRef& Ref)
			{
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				UControlRig* ControlRig = TrackTarget.ControlRig;
				const URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
				if (FileTrack.Sections.IsEmpty() || !ControlRig || !Hierarchy || !TrackTarget.Track)
				{
					return;
				}
				for (int32 SectionIndex = 1; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
				{
					const bool bHasSpaces = FileTrack.Sections[SectionIndex].Controls.ContainsByPredicate([](const FUSDAnimControl& Control)
					{
						return Control.bHasSpaceChannel;
					});
					if (bHasSpaces)
					{
						Warn(FString::Printf(TEXT("%s of '%s' has spaces on a section other than its first, which aren't imported"), *TrackLabel(FileTrack), *GetFileComponent(Ref).Name));
						break;
					}
				}
				const FUSDAnimBakedRig* BakedRig = GetFileComponent(Ref).BakedRigs.FindByPredicate([&Ref](const FUSDAnimBakedRig& Candidate)
				{
					return Candidate.TrackIndex == Ref.Track;
				});
				if (KeepsTargetStructure(TrackTarget))
				{
					KeepTargetSpaces(Ref, BakedRig);
					return;
				}

				for (const FUSDAnimControl& FileControl : FileTrack.Sections[0].Controls)
				{
					FControlTarget* Target = TrackTarget.Controls.Find(FileControl.Name);
					const FUSDAnimSpaceChannel& FileSpace = FileControl.SpaceChannel;
					// With Replace or Insert, an authored Parent default also replaces the target's space
					const bool bWritesParentDefault = FileSpace.bHasDefaultValue && FileSpace.DefaultValue.Type == EUSDAnimSpaceType::Parent
						&& Options.Merge != EUSDAnimImportMerge::Additive;
					const bool bHasSpaces = !FileSpace.Times.IsEmpty() || (FileSpace.bHasDefaultValue && FileSpace.DefaultValue.Type != EUSDAnimSpaceType::Parent) || bWritesParentDefault;
					if (!Target || !Target->IsImported() || !FileControl.bHasSpaceChannel || !bHasSpaces || !IsTransformControl(Target->Type) || Target->bUseBaked)
					{
						continue;
					}
					// Spaces outside the source range: no key in it, and the parent space at its first frame
					const bool bSpacesInRange = TrackTarget.Sections.IsValidIndex(0) && !TrackTarget.Sections[0].bOutsideSourceRange
						&& (FileSpace.Times.ContainsByPredicate([this](int32 Time)
						{
							return Times.IsInRange(Time);
						}) || EvaluateFileSpace(FileSpace, Times.FileStart).Type != EUSDAnimSpaceType::Parent || bWritesParentDefault);
					if (Times.bClipToRange && !bSpacesInRange)
					{
						Messages.Infos.Add(FString::Printf(TEXT("The spaces of control '%s' are outside the source range, so none are created"), *FileControl.Name));
						continue;
					}
					if (!Options.bCreateSpaces)
					{
						UseBaked(BakedRig, *Target, TEXT("space creation is off"));
						continue;
					}

					FSpacePlan Plan;
					Plan.ControlName = Target->Name;
					Plan.FileChannel = &FileSpace;
					Plan.Track = Ref;
					Plan.FileControlName = FileControl.Name;
					FString Unresolved;
					TArray<FUSDAnimSpace> Spaces = FileSpace.Values;
					if (FileSpace.bHasDefaultValue)
					{
						Spaces.Add(FileSpace.DefaultValue);
					}
					for (const FUSDAnimSpace& Space : Spaces)
					{
						if (Space.Type != EUSDAnimSpaceType::ControlRig || Plan.Elements.Contains(SpaceKey(Space)))
						{
							continue;
						}
						const FRigElementKey Element = ResolveElement(*ControlRig, Space.ElementType, Space.ElementName);
						if (!Element.IsValid())
						{
							Unresolved = SpaceKey(Space);
							break;
						}
						Plan.Elements.Add(SpaceKey(Space), Element);
					}
					if (!Unresolved.IsEmpty())
					{
						UseBaked(BakedRig, *Target, FString::Printf(TEXT("its space '%s' isn't on the rig"), *Unresolved));
						continue;
					}
					if (bPreview)
					{
						continue;
					}

					// With the hierarchy in the transaction, undo puts the control back in the space it had, as after the space picker
					ControlRig->GetHierarchy()->Modify();
					const FRigElementKey ControlKey(Target->Name, ERigElementType::Control);
					for (const TPair<FString, FRigElementKey>& Element : Plan.Elements)
					{
						const bool bAlwaysListed = Element.Value == URigHierarchy::GetDefaultParentKey() || Element.Value == URigHierarchy::GetWorldSpaceReferenceKey()
							|| Element.Value == Hierarchy->GetDefaultParent(ControlKey);
						if (!bAlwaysListed)
						{
							UControlRigSequencerEditorLibrary::AddControlRigAvailableSpace(ControlRig, Target->Name, Element.Value);
						}
					}
					// The library's creation path as it is: it adds the channel before it modifies the section, as the engine's space paths do
					UControlRigSequencerEditorLibrary::GetSpaceChannel(Request.Sequence, ControlRig, Target->Name, true);
					const TArray<UMovieSceneSection*>& Sections = TrackTarget.Track->GetAllSections();
					Plan.Section = Sections.IsEmpty() ? nullptr : Cast<UMovieSceneControlRigParameterSection>(Sections[0]);
					if (!Plan.Section || !Plan.Section->GetSpaceChannel(Target->Name))
					{
						Warn(FString::Printf(TEXT("Control '%s' has no space channel to import its spaces into"), *FileControl.Name));
						continue;
					}
					Plan.bReplace = CreatedSections.Contains(Plan.Section);
					MarkInsertSection(*Plan.Section, nullptr);
					SpacePlans.Add(MakeUnique<FSpacePlan>(MoveTemp(Plan)));
				}
			}

			/** A rig element by its type and name, through the control name map or else the hierarchy's renames; invalid when it isn't on the rig. */
			FRigElementKey ResolveElement(const UControlRig& ControlRig, const FString& TypeName, const FString& Name) const
			{
				const URigHierarchy* Hierarchy = ControlRig.GetHierarchy();
				const int64 TypeValue = StaticEnum<ERigElementType>()->GetValueByNameString(TypeName);
				if (!Hierarchy || TypeValue == INDEX_NONE)
				{
					return FRigElementKey();
				}
				const ERigElementType ElementType = static_cast<ERigElementType>(TypeValue);
				if (ElementType == ERigElementType::Control)
				{
					if (const FName* MappedName = Options.ControlNameMap.Find(FName(*Name)))
					{
						const FRigControlElement* Mapped = ControlRig.FindControl(*MappedName);
						return Mapped ? Mapped->GetKey() : FRigElementKey();
					}
					if (const FRigControlElement* Control = ControlRig.FindControl(FName(*Name)))
					{
						return Control->GetKey();
					}
				}
				const FRigElementKey Key(FName(*Name), ElementType);
				if (Hierarchy->Contains(Key))
				{
					return Key;
				}
				const FName NewName = FollowRenames(*Hierarchy, ElementType, FName(*Name), GetRenamedElements(*Hierarchy, ElementType));
				return NewName.IsNone() ? FRigElementKey() : FRigElementKey(NewName, ElementType);
			}

			/** Adds a placeholder entry per file control of a section; FinalizeControls fills in their final status. */
			void AddControlEntries(const FFileRef& Ref, int32 SectionIndex)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				const bool bOutsideSourceRange = TrackTarget.Sections[SectionIndex].bOutsideSourceRange;
				for (const FUSDAnimControl& FileControl : GetFileTrack(Ref).Sections[SectionIndex].Controls)
				{
					const FString Type = StaticEnum<ERigControlType>()->GetNameStringByValue(static_cast<int64>(FileControl.ControlType));
					if (bOutsideSourceRange)
					{
						AddEntry(4, FString::Printf(TEXT("%s (%s)"), *FileControl.Name, *Type), EUSDAnimMatchStatus::Skipped, TEXT("outside the source range"));
						continue;
					}
					const int32 EntryIndex = AddEntry(4, FString::Printf(TEXT("%s (%s)"), *FileControl.Name, *Type), EUSDAnimMatchStatus::Matched);
					if (FControlTarget* Target = TrackTarget.Controls.Find(FileControl.Name))
					{
						Target->EntryIndices.Add(EntryIndex);
					}
				}
			}

			// Transform and Attach tracks

			UMovieSceneTrack* FindOrAddTrack(const FGuid& Binding, TSubclassOf<UMovieSceneTrack> TrackClass, bool& bOutCreated, EUSDAnimMatchStatus& OutStatus)
			{
				bOutCreated = false;
				OutStatus = EUSDAnimMatchStatus::Matched;
				if (UMovieSceneTrack* Existing = MovieScene->FindTrack(TrackClass, Binding))
				{
					return Existing;
				}
				if (!Options.bCreateMissingData)
				{
					OutStatus = EUSDAnimMatchStatus::Missing;
					return nullptr;
				}
				OutStatus = EUSDAnimMatchStatus::WillCreate;
				if (bPreview)
				{
					return nullptr;
				}
				UMovieSceneTrack* Track = UMovieSceneBindingExtensions::AddTrack(FMovieSceneBindingProxy(Binding, Request.Sequence), TrackClass);
				bOutCreated = Track != nullptr;
				return Track;
			}

			void ImportTransformTrack(const FFileRef& Ref)
			{
				if (SkipTrackOutsideSourceRange(Ref))
				{
					return;
				}
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				const FUSDAnimComponent& FileComponent = GetFileComponent(Ref);
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;
				UMovieSceneTrack* Track = FindOrAddTrack(GetComponentTarget(Ref).Binding, UMovieScene3DTransformTrack::StaticClass(), TrackTarget.bCreated, Status);
				TrackTarget.EntryIndex = AddEntry(2, TrackLabel(FileTrack), Status);
				if (!Track)
				{
					return;
				}
				TrackTarget.Track = Track;
				TrackTarget.BakedTransforms = FileComponent.Kind == EUSDAnimComponentKind::ActorRoot ? &File.Characters[Ref.Character].BakedTransforms : &FileComponent.BakedTransforms;
				if (Options.bPreferBakedTransforms && !TrackTarget.BakedTransforms->IsEmpty())
				{
					TrackTarget.bUseBaked = true;
				}
				if (Options.bImportRelative && FileComponent.Kind == EUSDAnimComponentKind::ActorRoot)
				{
					const TArray<double>& StartValues = Targets[Ref.Character].RelativeStartValues;
					if (!StartValues.IsEmpty())
					{
						TrackTarget.RelativeRootValues = StartValues;
						for (const FUSDAnimSection& FileSection : FileTrack.Sections)
						{
							for (const FUSDAnimConstraint& FileConstraint : FileSection.Constraints)
							{
								FParentSpaceConstraint& Constraint = TrackTarget.ParentSpaceConstraints.AddDefaulted_GetRef();
								CopyToChannel(FileConstraint.Active, Constraint.Active);
								Constraint.Channels = GetParentSpaceChannels(FileConstraint);
							}
						}
					}
					else
					{
						Warn(FString::Printf(TEXT("'%s' has no actor to import its Transform track relative to, so its keys are imported as they are"), *FileComponent.Name));
					}
				}
				if (!bPreview)
				{
					Track->Modify();
					if (TrackTarget.bCreated)
					{
						Track->SetEvalDisabled(FileTrack.bEvalDisabled);
					}
				}

				TrackTarget.Sections.SetNum(FileTrack.Sections.Num());
				for (int32 SectionIndex = 0; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
				{
					AddSectionEntry(Ref, SectionIndex);
					QueueConstraints(Ref, SectionIndex);
				}
			}

			/** Finds or creates the target section of each file section of a Transform track that goes into an anim layer, or of each one that doesn't, and plans its keys. */
			void ImportTransformSections(const FFileRef& Ref, bool bLayerSections)
			{
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				UMovieSceneTrack* Track = TrackTarget.Track;
				if (!Track)
				{
					return;
				}
				for (int32 SectionIndex = 0; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
				{
					const FUSDAnimSection& FileSection = FileTrack.Sections[SectionIndex];
					FSectionTarget& SectionTarget = TrackTarget.Sections[SectionIndex];
					if (SectionTarget.bToLayer != bLayerSections || SectionTarget.bOutsideSourceRange)
					{
						continue;
					}
					MatchUnlayeredSection(TrackTarget, SectionTarget, FileSection);
					if (IsRelativeSection(Ref, SectionIndex) && Result.Match.Entries.IsValidIndex(SectionTarget.EntryIndex))
					{
						const int32 NumChannels = TrackTarget.RelativeRootValues.Num();
						int32 NumHeld = 0;
						for (int32 ChannelIndex = 0; ChannelIndex < NumChannels; ++ChannelIndex)
						{
							NumHeld += IsInParentSpace(Ref, ChannelIndex, Times.FileStart) ? 1 : 0;
						}
						Result.Match.Entries[SectionTarget.EntryIndex].Detail = NumHeld == 0 ? TEXT("relative: starts from the actor's transform at the import frame")
							: NumHeld == NumChannels ? TEXT("not relative: it starts under a constraint or attachment")
							: TEXT("relative, except the channels a constraint holds at the export start");
					}
					UMovieScene3DTransformSection* Section = Cast<UMovieScene3DTransformSection>(SectionTarget.Section);
					if (!Section || bPreview)
					{
						continue;
					}

					if (SectionTarget.bCreated)
					{
						ApplyCreatedSection(*Track, *Section, FileSection, SectionTarget.bLayered);
						if (FileSection.bHasTransformMask)
						{
							Section->SetMask(FMovieSceneTransformMask(static_cast<EMovieSceneTransformChannel>(FileSection.TransformMask)));
						}
						Section->SetUseQuaternionInterpolation(FileSection.bQuaternionInterpolation);
					}
					else
					{
						MarkInsertSection(*Section, &FileSection);
						if (FileSection.bHasTransformMask)
						{
							TransformMasksBefore.FindOrAdd(Section, Section->GetMask());
							Section->SetMask(FMovieSceneTransformMask(Section->GetMask().GetChannels() | static_cast<EMovieSceneTransformChannel>(FileSection.TransformMask)));
						}
					}
					ImportSectionTimeWarp(*Section, SectionTarget, FileSection);
					SectionKeysPlans.Add({ FFileRef{ Ref.Character, Ref.Component, Ref.Track, SectionIndex }, Section, SectionTarget.bCreated });
				}
			}

			void QueueConstraints(const FFileRef& Ref, int32 SectionIndex)
			{
				const FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				if (TrackTarget.Sections.IsValidIndex(SectionIndex) && TrackTarget.Sections[SectionIndex].bOutsideSourceRange)
				{
					return;
				}
				const FUSDAnimSection& FileSection = GetFileTrack(Ref).Sections[SectionIndex];
				for (int32 ConstraintIndex = 0; ConstraintIndex < FileSection.Constraints.Num(); ++ConstraintIndex)
				{
					ConstraintQueue.Add({ Ref.Character, Ref.Component, Ref.Track, SectionIndex, ConstraintIndex });
				}
			}

			void ImportAttachTrack(const FFileRef& Ref)
			{
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				if (!Options.bImportAttachments)
				{
					AddEntry(2, TrackLabel(FileTrack), EUSDAnimMatchStatus::Skipped, TEXT("importing attachments is off"));
					return;
				}
				if (SkipTrackOutsideSourceRange(Ref))
				{
					return;
				}
				EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;
				if (IsBlendingMerge())
				{
					// Created only when one of the file's attach sections isn't kept (ImportAttachSection)
					TrackTarget.Track = MovieScene->FindTrack(UMovieScene3DAttachTrack::StaticClass(), GetComponentTarget(Ref).Binding);
					Status = TrackTarget.Track ? EUSDAnimMatchStatus::Matched : Options.bCreateMissingData ? EUSDAnimMatchStatus::WillCreate : EUSDAnimMatchStatus::Missing;
				}
				else
				{
					TrackTarget.Track = FindOrAddTrack(GetComponentTarget(Ref).Binding, UMovieScene3DAttachTrack::StaticClass(), TrackTarget.bCreated, Status);
				}
				TrackTarget.EntryIndex = AddEntry(2, TrackLabel(FileTrack), Status);
				if (!TrackTarget.Track && !((bPreview || IsBlendingMerge()) && Status == EUSDAnimMatchStatus::WillCreate))
				{
					return;
				}
				if (TrackTarget.Track && TrackTarget.bCreated)
				{
					TrackTarget.Track->SetEvalDisabled(FileTrack.bEvalDisabled);
				}
				for (int32 SectionIndex = 0; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
				{
					// The entry goes under its track now; ImportAttachSection sets its status
					const int32 EntryIndex = AddEntry(3, AttachLabel(FileTrack.Sections[SectionIndex].Attach), EUSDAnimMatchStatus::Matched);
					AttachQueue.Add({ FFileRef{ Ref.Character, Ref.Component, Ref.Track, SectionIndex }, EntryIndex });
				}
			}

			static FString AttachLabel(const FUSDAnimAttach& Attach)
			{
				return FString::Printf(TEXT("Attach to %s"), Attach.Parent.ActorLabel.IsEmpty() ? *Attach.Parent.BindingGuid.ToString() : *Attach.Parent.ActorLabel);
			}

			// Targets of constraints and attach sections

			AActor* FindActorByLabel(const FString& Label) const
			{
				if (!World || Label.IsEmpty())
				{
					return nullptr;
				}
				for (TActorIterator<AActor> It(World); It; ++It)
				{
					if (It->GetActorLabel() == Label)
					{
						return *It;
					}
				}
				return nullptr;
			}

			/** The actor binding of this sequence that binds the actor. */
			FGuid FindActorBinding(const AActor* Actor) const
			{
				const UMovieScene& ConstMovieScene = *MovieScene;
				for (const FMovieSceneBinding& Binding : ConstMovieScene.GetBindings())
				{
					if (FindFirstBoundObject(Binding.GetObjectGuid()) == Actor)
					{
						return Binding.GetObjectGuid();
					}
				}
				return FGuid();
			}

			/** The actor of a target that isn't in the file: its binding confirmed by its actor label, else an actor with that label. */
			AActor* FindTargetActor(const FUSDAnimTarget& Target) const
			{
				if (Target.BindingSpace == EUSDAnimBindingSpace::Local && Target.BindingGuid.IsValid() && MovieScene->FindBinding(Target.BindingGuid))
				{
					AActor* Actor = GetOwningActor(FindFirstBoundObject(Target.BindingGuid));
					if (Actor && (Target.ActorLabel.IsEmpty() || Actor->GetActorLabel() == Target.ActorLabel))
					{
						return Actor;
					}
				}
				return FindActorByLabel(Target.ActorLabel);
			}

			/** A Control Rig of the actor's bindings made from the asset; the TrackIndex-th when there are several. */
			UControlRig* FindActorRig(const AActor* Actor, const FString& Asset, int32 TrackIndex) const
			{
				TArray<UControlRig*> Rigs;
				const UMovieScene& ConstMovieScene = *MovieScene;
				for (const FMovieSceneBinding& Binding : ConstMovieScene.GetBindings())
				{
					if (GetOwningActor(FindFirstBoundObject(Binding.GetObjectGuid())) != Actor)
					{
						continue;
					}
					for (UMovieSceneTrack* Track : Binding.GetTracks())
					{
						const UMovieSceneControlRigParameterTrack* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(Track);
						UControlRig* ControlRig = RigTrack ? RigTrack->GetControlRig() : nullptr;
						if (ControlRig && GetRigAsset(*ControlRig) == Asset)
						{
							Rigs.Add(ControlRig);
						}
					}
				}
				return Rigs.IsValidIndex(TrackIndex) ? Rigs[TrackIndex] : (Rigs.IsEmpty() ? nullptr : Rigs[0]);
			}

			/** The rig control for a file control name: through the track's resolved controls, else the control name map, FindControl and the renames. */
			FName ResolveControlName(const FTrackTarget* TrackTarget, const UControlRig& ControlRig, const FString& FileName) const
			{
				if (TrackTarget)
				{
					if (const FControlTarget* Target = TrackTarget->Controls.Find(FileName); Target && Target->IsImported())
					{
						return Target->Name;
					}
				}
				const FRigElementKey Element = ResolveElement(ControlRig, TEXT("Control"), FileName);
				return Element.IsValid() ? Element.Name : NAME_None;
			}

			/** The object and attachment of a constraint target or attach parent in the target sequence or level. */
			bool ResolveTarget(const FUSDAnimTarget& Target, FResolvedTarget& OutTarget, FString& OutReason)
			{
				AActor* Actor = nullptr;
				USceneComponent* Component = nullptr;
				const FCharacterTarget* CharacterTarget = Targets.IsValidIndex(Target.FileCharacterIndex) && Targets[Target.FileCharacterIndex].RootBinding.IsValid()
					? &Targets[Target.FileCharacterIndex] : nullptr;
				if (CharacterTarget)
				{
					Actor = CharacterTarget->Actor;
					const FComponentTarget* ComponentTarget = CharacterTarget->Components.IsValidIndex(Target.FileComponentIndex) ? &CharacterTarget->Components[Target.FileComponentIndex] : nullptr;
					if (Target.Kind == EUSDAnimTargetKind::Control)
					{
						const FTrackTarget* TrackTarget = ComponentTarget && ComponentTarget->Tracks.IsValidIndex(Target.FileTrackIndex) ? &ComponentTarget->Tracks[Target.FileTrackIndex] : nullptr;
						UControlRig* ControlRig = TrackTarget ? TrackTarget->ControlRig : nullptr;
						if (!ControlRig)
						{
							OutReason = FString::Printf(TEXT("the rig of control '%s' wasn't imported"), *Target.ControlName);
							return false;
						}
						OutTarget.Object = ControlRig;
						OutTarget.Attachment = ResolveControlName(TrackTarget, *ControlRig, Target.ControlName);
						if (OutTarget.Attachment.IsNone())
						{
							OutReason = FString::Printf(TEXT("control '%s' isn't on the rig"), *Target.ControlName);
							return false;
						}
						return true;
					}
					Component = ComponentTarget ? Cast<USceneComponent>(ComponentTarget->BoundObject) : nullptr;
				}
				else
				{
					Actor = FindTargetActor(Target);
					if (Actor && Target.Kind == EUSDAnimTargetKind::Control)
					{
						UControlRig* ControlRig = FindActorRig(Actor, Target.ControlRigAsset, Target.ControlRigTrackIndex);
						OutTarget.Object = ControlRig;
						OutTarget.Attachment = ControlRig ? ResolveControlName(nullptr, *ControlRig, Target.ControlName) : NAME_None;
						if (!ControlRig || OutTarget.Attachment.IsNone())
						{
							OutReason = FString::Printf(TEXT("'%s' has no Control Rig track with control '%s'"), *Actor->GetActorLabel(), *Target.ControlName);
							return false;
						}
						return true;
					}
				}
				if (!Component)
				{
					Component = FindSceneComponent(Actor, Target.ComponentName);
				}
				if (!Component)
				{
					OutReason = FString::Printf(TEXT("'%s' isn't in the sequence or the level"), Target.ActorLabel.IsEmpty() ? *Target.BindingGuid.ToString() : *Target.ActorLabel);
					return false;
				}
				OutTarget.Object = Component;
				OutTarget.Attachment = Target.SocketName.IsEmpty() ? NAME_None : FName(*Target.SocketName);
				return true;
			}

			// Constraints

			void ImportConstraints()
			{
				ConstraintQueue.Sort([this](const FFileRef& A, const FFileRef& B)
				{
					return GetFileTrack(A).Sections[A.Section].Constraints[A.Item].EvaluationOrder < GetFileTrack(B).Sections[B.Section].Constraints[B.Item].EvaluationOrder;
				});
				// A component keyed from baked transforms takes none of its constraints, so one that can't be made sends it to baked data first
				for (const FFileRef& Ref : ConstraintQueue)
				{
					FTrackTarget& TrackTarget = GetTrackTarget(Ref);
					if (KeepsTargetStructure(TrackTarget))
					{
						continue;
					}
					const FUSDAnimConstraint& FileConstraint = GetFileTrack(Ref).Sections[Ref.Section].Constraints[Ref.Item];
					const bool bComponentChild = FileConstraint.Child.Kind != EUSDAnimTargetKind::Control;
					const bool bImported = !Times.bClipToRange || HasStateInSourceRange(FileConstraint.Active);
					if (bComponentChild && bImported && TrackTarget.Track && TrackTarget.BakedTransforms && !TrackTarget.BakedTransforms->IsEmpty() && !CanMakeComponentConstraint(Ref))
					{
						TrackTarget.bUseBaked = true;
					}
				}
				for (const FFileRef& Ref : ConstraintQueue)
				{
					ImportConstraint(Ref);
				}
				DropBakedComponentConstraints();
			}

			/** Whether a constraint on a component passes the checks ImportConstraint makes before creating it. */
			bool CanMakeComponentConstraint(const FFileRef& Ref)
			{
				if (!Options.bCreateConstraints || !bLibrarySequencer)
				{
					return false;
				}
				UObject* BoundObject = GetComponentTarget(Ref).BoundObject;
				const AActor* BoundActor = Cast<AActor>(BoundObject);
				if (!(BoundActor ? BoundActor->GetRootComponent() : Cast<USceneComponent>(BoundObject)))
				{
					// A preview takes a child the import would create as there
					return bPreview;
				}
				FResolvedTarget Parent;
				FString Reason;
				return ResolveTarget(GetFileTrack(Ref).Sections[Ref.Section].Constraints[Ref.Item].Parent, Parent, Reason);
			}

			/** Removes the constraints made for, and the active keys planned for, components that a constraint failing later sent to baked data. */
			void DropBakedComponentConstraints()
			{
				ConstraintPlans.RemoveAll([this](const FConstraintPlan& Plan)
				{
					const FUSDAnimConstraint& FileConstraint = GetFileTrack(Plan.Ref).Sections[Plan.Ref.Section].Constraints[Plan.Ref.Item];
					if (FileConstraint.Child.Kind == EUSDAnimTargetKind::Control || !GetTrackTarget(Plan.Ref).bUseBaked)
					{
						return false;
					}
					if (Plan.bCreated && Plan.Constraint && World)
					{
						// The removal path without compensation, as the keys are the file's
						FConstraintsManagerController::Get(World).RemoveConstraint(Plan.Constraint, true);
					}
					SetEntryStatus(Plan.EntryIndex, EUSDAnimMatchStatus::UsesBaked, TEXT("its child is keyed from baked transforms"));
					return true;
				});
			}

			/** Keys the constraint's child from baked data instead; the report shows why. */
			void ConstraintChildUsesBaked(const FFileRef& Ref, const FString& Label, const FString& Reason)
			{
				const FUSDAnimConstraint& FileConstraint = GetFileTrack(Ref).Sections[Ref.Section].Constraints[Ref.Item];
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				bool bBaked = false;
				if (FileConstraint.Child.Kind == EUSDAnimTargetKind::Control)
				{
					if (FControlTarget* Target = TrackTarget.Controls.Find(FileConstraint.Child.ControlName))
					{
						const FUSDAnimBakedRig* BakedRig = GetFileComponent(Ref).BakedRigs.FindByPredicate([&Ref](const FUSDAnimBakedRig& Candidate)
						{
							return Candidate.TrackIndex == Ref.Track;
						});
						bBaked = Target->IsImported() && UseBaked(BakedRig, *Target, FString::Printf(TEXT("its constraint wasn't recreated: %s"), *Reason));
					}
				}
				else if (TrackTarget.BakedTransforms && !TrackTarget.BakedTransforms->IsEmpty())
				{
					TrackTarget.bUseBaked = true;
					bBaked = true;
				}
				else
				{
					Warn(FString::Printf(TEXT("%s wasn't recreated (%s) and the file has no baked transforms for its child; the child's keys are imported as they are"), *Label, *Reason));
				}
				AddEntry(4, Label, bBaked ? EUSDAnimMatchStatus::UsesBaked : EUSDAnimMatchStatus::Missing, Reason);
			}

			void ImportConstraint(const FFileRef& Ref)
			{
				const FUSDAnimConstraint& FileConstraint = GetFileTrack(Ref).Sections[Ref.Section].Constraints[Ref.Item];
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				const FString Label = FString::Printf(TEXT("Constraint %s -> %s"),
					FileConstraint.Child.ControlName.IsEmpty() ? *File.Characters[Ref.Character].BindingName : *FileConstraint.Child.ControlName,
					FileConstraint.Parent.ControlName.IsEmpty() ? *FileConstraint.Parent.ActorLabel : *FileConstraint.Parent.ControlName);
				if (!TrackTarget.Track)
				{
					return;
				}
				// A control the control filter or selection leaves out takes nothing from the file, its constraints included
				if (FileConstraint.Child.Kind == EUSDAnimTargetKind::Control)
				{
					const FControlTarget* ChildTarget = TrackTarget.Controls.Find(FileConstraint.Child.ControlName);
					if (ChildTarget && ChildTarget->Status == EUSDAnimMatchStatus::Skipped)
					{
						AddEntry(4, Label, EUSDAnimMatchStatus::Skipped, ChildTarget->Detail);
						return;
					}
				}
				if (Times.bClipToRange && !HasStateInSourceRange(FileConstraint.Active))
				{
					AddEntry(4, Label, EUSDAnimMatchStatus::Skipped, TEXT("outside the source range"));
					return;
				}
				// A blending merge keeps the target's constraints; the child blends from baked data where the file's is active
				if (KeepsTargetStructure(TrackTarget))
				{
					AddEntry(4, Label, EUSDAnimMatchStatus::Skipped, TEXT("kept: the merge blends"));
					if (!IsActiveInSourceRange(FileConstraint.Active))
					{
						return;
					}
					if (FileConstraint.Child.Kind != EUSDAnimTargetKind::Control)
					{
						BlendComponentFromBaked(Ref, TEXT("its constraint in the file can't blend"));
					}
					else if (FControlTarget* ChildTarget = TrackTarget.Controls.Find(FileConstraint.Child.ControlName); ChildTarget && ChildTarget->IsImported())
					{
						const FUSDAnimBakedRig* BakedRig = GetFileComponent(Ref).BakedRigs.FindByPredicate([&Ref](const FUSDAnimBakedRig& Candidate)
						{
							return Candidate.TrackIndex == Ref.Track;
						});
						BlendFromBaked(BakedRig, *ChildTarget, TEXT("its constraint in the file can't blend"));
					}
					return;
				}
				if (!Options.bCreateConstraints)
				{
					ConstraintChildUsesBaked(Ref, Label, TEXT("constraint creation is off"));
					return;
				}
				if (!bLibrarySequencer)
				{
					ConstraintChildUsesBaked(Ref, Label, TEXT("constraints need the sequence open in Sequencer"));
					return;
				}

				FResolvedTarget Child;
				FString Reason;
				if (FileConstraint.Child.Kind == EUSDAnimTargetKind::Control)
				{
					Child.Object = TrackTarget.ControlRig;
					Child.Attachment = TrackTarget.ControlRig ? ResolveControlName(&TrackTarget, *TrackTarget.ControlRig, FileConstraint.Child.ControlName) : NAME_None;
				}
				else
				{
					UObject* BoundObject = GetComponentTarget(Ref).BoundObject;
					AActor* BoundActor = Cast<AActor>(BoundObject);
					Child.Object = BoundActor ? BoundActor->GetRootComponent() : Cast<USceneComponent>(BoundObject);
					Child.Attachment = FileConstraint.Child.SocketName.IsEmpty() ? NAME_None : FName(*FileConstraint.Child.SocketName);
				}
				if (!Child.Object || (FileConstraint.Child.Kind == EUSDAnimTargetKind::Control && Child.Attachment.IsNone()))
				{
					if (!bPreview)
					{
						ConstraintChildUsesBaked(Ref, Label, TEXT("its child isn't in the target"));
					}
					else
					{
						AddEntry(4, Label, EUSDAnimMatchStatus::WillCreate);
					}
					return;
				}
				FResolvedTarget Parent;
				if (!ResolveTarget(FileConstraint.Parent, Parent, Reason))
				{
					ConstraintChildUsesBaked(Ref, Label, Reason);
					return;
				}
				// Baked component keys are world transforms, which a constraint would apply on top of
				if (FileConstraint.Child.Kind != EUSDAnimTargetKind::Control && TrackTarget.bUseBaked)
				{
					AddEntry(4, Label, EUSDAnimMatchStatus::UsesBaked, TEXT("its child is keyed from baked transforms"));
					return;
				}
				const ETransformConstraintType Type = ToEngineConstraintType(FileConstraint.Type);
				UTickableTransformConstraint* Constraint = FindExistingConstraint(Child, Parent, Type);
				if (bPreview)
				{
					AddEntry(4, Label, Constraint ? EUSDAnimMatchStatus::Matched : EUSDAnimMatchStatus::WillCreate);
					return;
				}

				const bool bCreated = Constraint == nullptr;
				if (!Constraint)
				{
					// The creation path compensates the child's keys, which the file already holds
					const TArray<FChannelSnapshot> Snapshot = SnapshotChannels(*TrackTarget.Track);
					Constraint = Cast<UTickableTransformConstraint>(UControlRigSequencerEditorLibrary::AddConstraintBetween(World, Type, Child.Object, Child.Attachment,
						Parent.Object, Parent.Attachment, FileConstraint.bMaintainOffset, EControlRigConstraintCreationTime::Infinite));
					RestoreChannels(Snapshot);
					if (!Constraint)
					{
						ConstraintChildUsesBaked(Ref, Label, TEXT("the constraint couldn't be created"));
						return;
					}
					FillConstraint(*Constraint, FileConstraint);
				}

				UMovieSceneSection* Section = nullptr;
				IMovieSceneConstrainedSection* ConstrainedSection = nullptr;
				for (UMovieSceneSection* Candidate : TrackTarget.Track->GetAllSections())
				{
					IMovieSceneConstrainedSection* Constrained = Cast<IMovieSceneConstrainedSection>(Candidate);
					if (Constrained && Constrained->HasConstraintChannel(Constraint->ConstraintID))
					{
						Section = Candidate;
						ConstrainedSection = Constrained;
						break;
					}
				}
				if (!Section || !ConstrainedSection)
				{
					Warn(FString::Printf(TEXT("%s isn't on a section of its child's track, so its active keys aren't imported"), *Label));
					AddEntry(4, Label, bCreated ? EUSDAnimMatchStatus::WillCreate : EUSDAnimMatchStatus::Matched, TEXT("without its active keys"));
					return;
				}
				const bool bReplace = bCreated && CreatedSections.Contains(Section);
				if (bCreated && !bReplace)
				{
					// Inactive outside the inserted range, as the target didn't have it
					if (FConstraintAndActiveChannel* Channel = ConstrainedSection->GetConstraintChannel(Constraint->ConstraintID))
					{
						Channel->ActiveChannel.ClearDefault();
					}
				}
				MarkInsertSection(*Section, nullptr);
				if (UMovieSceneControlRigParameterSection* RigSection = Cast<UMovieSceneControlRigParameterSection>(Section))
				{
					SectionsToReconstruct.Add(RigSection);
				}
				const int32 EntryIndex = AddEntry(4, Label, bCreated ? EUSDAnimMatchStatus::WillCreate : EUSDAnimMatchStatus::Matched, bCreated ? FString() : FString(TEXT("already in the sequence")));
				ConstraintPlans.Add({ Section, Constraint->ConstraintID, &FileConstraint.Active, bReplace, Ref, Constraint, bCreated, EntryIndex });
			}

			static bool IsHandleOf(const UTransformableHandle* Handle, const FResolvedTarget& Target)
			{
				if (const UTransformableControlHandle* ControlHandle = Cast<UTransformableControlHandle>(Handle))
				{
					return ControlHandle->ControlRig.Get() == Target.Object && ControlHandle->ControlName == Target.Attachment;
				}
				if (const UTransformableComponentHandle* ComponentHandle = Cast<UTransformableComponentHandle>(Handle))
				{
					return ComponentHandle->Component.Get() == Target.Object && ComponentHandle->SocketName == Target.Attachment;
				}
				return false;
			}

			UTickableTransformConstraint* FindExistingConstraint(const FResolvedTarget& Child, const FResolvedTarget& Parent, ETransformConstraintType Type) const
			{
				for (UTickableConstraint* Candidate : UControlRigSequencerEditorLibrary::GetConstraintsForObject(World, Child.Object, Child.Attachment))
				{
					UTickableTransformConstraint* Constraint = Cast<UTickableTransformConstraint>(Candidate);
					if (Constraint && static_cast<ETransformConstraintType>(Constraint->GetType()) == Type && IsHandleOf(Constraint->ParentTRSHandle, Parent))
					{
						return Constraint;
					}
				}
				return nullptr;
			}

			static TArray<FChannelSnapshot> SnapshotChannels(UMovieSceneTrack& Track)
			{
				TArray<FChannelSnapshot> Snapshot;
				for (UMovieSceneSection* Section : Track.GetAllSections())
				{
					const FMovieSceneChannelProxy& Proxy = Section->GetChannelProxy();
					for (FMovieSceneFloatChannel* Channel : Proxy.GetChannels<FMovieSceneFloatChannel>())
					{
						FChannelSnapshot& Entry = Snapshot.AddDefaulted_GetRef();
						Entry.FloatChannel = Channel;
						CopyFromChannel(*Channel, Entry.Data);
					}
					for (FMovieSceneDoubleChannel* Channel : Proxy.GetChannels<FMovieSceneDoubleChannel>())
					{
						FChannelSnapshot& Entry = Snapshot.AddDefaulted_GetRef();
						Entry.DoubleChannel = Channel;
						CopyFromChannel(*Channel, Entry.Data);
					}
				}
				return Snapshot;
			}

			static void RestoreChannels(const TArray<FChannelSnapshot>& Snapshot)
			{
				for (const FChannelSnapshot& Entry : Snapshot)
				{
					if (Entry.FloatChannel)
					{
						CopyToChannel(Entry.Data, *Entry.FloatChannel);
					}
					else if (Entry.DoubleChannel)
					{
						CopyToChannel(Entry.Data, *Entry.DoubleChannel);
					}
				}
			}

			void FillConstraint(UTickableTransformConstraint& Constraint, const FUSDAnimConstraint& FileConstraint)
			{
				Constraint.Modify();
				Constraint.bMaintainOffset = FileConstraint.bMaintainOffset;
				Constraint.bDynamicOffset = FileConstraint.bDynamicOffset;
				Constraint.Weight = FileConstraint.Weight;
				if (UTickableTranslationConstraint* Translation = Cast<UTickableTranslationConstraint>(&Constraint))
				{
					Translation->OffsetTranslation = FileConstraint.OffsetTranslation;
					Translation->AxisFilter = ToEngineAxisFilter(FileConstraint.AxisFilter);
				}
				else if (UTickableRotationConstraint* Rotation = Cast<UTickableRotationConstraint>(&Constraint))
				{
					Rotation->OffsetRotation = FileConstraint.OffsetRotation;
					Rotation->AxisFilter = ToEngineAxisFilter(FileConstraint.AxisFilter);
				}
				else if (UTickableScaleConstraint* Scale = Cast<UTickableScaleConstraint>(&Constraint))
				{
					Scale->OffsetScale = FileConstraint.OffsetScale;
					Scale->AxisFilter = ToEngineAxisFilter(FileConstraint.AxisFilter);
				}
				else if (UTickableParentConstraint* ParentConstraint = Cast<UTickableParentConstraint>(&Constraint))
				{
					ParentConstraint->OffsetTransform = FTransform(FileConstraint.OffsetRotation, FileConstraint.OffsetTranslation, FileConstraint.OffsetScale);
					ParentConstraint->TransformFilter.TranslationFilter = ToEngineAxisFilter(FileConstraint.TranslationFilter);
					ParentConstraint->TransformFilter.RotationFilter = ToEngineAxisFilter(FileConstraint.RotationFilter);
					ParentConstraint->TransformFilter.ScaleFilter = ToEngineAxisFilter(FileConstraint.ScaleFilter);
					ParentConstraint->SetScaling(FileConstraint.bScaling);
				}
				else if (UTickableLookAtConstraint* LookAt = Cast<UTickableLookAtConstraint>(&Constraint))
				{
					// Writes the protected Axis through its property
					const FStructProperty* AxisProperty = FindFProperty<FStructProperty>(UTickableLookAtConstraint::StaticClass(), TEXT("Axis"));
					if (AxisProperty && AxisProperty->Struct == TBaseStructure<FVector>::Get())
					{
						*AxisProperty->ContainerPtrToValuePtr<FVector>(LookAt) = FileConstraint.LookAtAxis;
					}
					else
					{
						Warn(FString::Printf(TEXT("LookAt constraint '%s' has no Axis property to import"), *FileConstraint.Name));
					}
				}
			}

			// Attach sections

			/** The actor binding of an attach parent: its paired character, its binding, or a level actor's binding, made when allowed. */
			FGuid ResolveAttachParent(const FUSDAnimTarget& Parent, bool& bOutWillCreate, FString& OutReason)
			{
				bOutWillCreate = false;
				if (Targets.IsValidIndex(Parent.FileCharacterIndex) && Targets[Parent.FileCharacterIndex].RootBinding.IsValid())
				{
					return Targets[Parent.FileCharacterIndex].RootBinding;
				}
				AActor* Actor = FindTargetActor(Parent);
				if (!Actor)
				{
					OutReason = FString::Printf(TEXT("'%s' isn't in the sequence or the level"), *Parent.ActorLabel);
					return FGuid();
				}
				const FGuid Existing = FindActorBinding(Actor);
				if (Existing.IsValid())
				{
					return Existing;
				}
				if (!Sequencer.IsValid())
				{
					OutReason = FString::Printf(TEXT("binding '%s' needs the sequence open in Sequencer"), *Actor->GetActorLabel());
					return FGuid();
				}
				bOutWillCreate = true;
				return bPreview ? FGuid() : Sequencer->GetHandleToObject(Actor, true);
			}

			/** Whether ResolveAttachParent would find or create a binding for Parent, without creating one. */
			bool CanResolveAttachParent(const FUSDAnimTarget& Parent) const
			{
				if (Targets.IsValidIndex(Parent.FileCharacterIndex) && Targets[Parent.FileCharacterIndex].RootBinding.IsValid())
				{
					return true;
				}
				AActor* Actor = FindTargetActor(Parent);
				return Actor && (FindActorBinding(Actor).IsValid() || Sequencer.IsValid());
			}

			void ImportAttachments()
			{
				MoveAttachSections();
				for (const FAttachTarget& AttachTarget : AttachQueue)
				{
					ImportAttachSection(AttachTarget);
				}
			}

			/**
			 * Insert: the attach sections of a binding whose Transform keys go into an existing section move with those keys. Without file attach sections,
			 * bounds after the import frame move later by the inserted length, so the gap keeps the attachment at the frame; with them, sections from the
			 * frame on move and one across it is split there, so the gap takes the file's.
			 */
			void MoveAttachSections()
			{
				if (bPreview)
				{
					return;
				}
				TSet<FGuid> InsertedBindings;
				for (const TPair<UMovieSceneSection*, TRange<FFrameNumber>>& Pair : PendingRanges)
				{
					const UMovieScene3DTransformTrack* TransformTrack = Pair.Key->GetTypedOuter<UMovieScene3DTransformTrack>();
					FGuid Binding;
					if (TransformTrack && MovieScene->FindTrackBinding(*TransformTrack, Binding))
					{
						InsertedBindings.Add(Binding);
					}
				}
				const FQualifiedFrameTime SplitTime(FFrameTime(Times.Start), MovieScene->GetTickResolution());
				for (int32 CharacterIndex = 0; CharacterIndex < Targets.Num(); ++CharacterIndex)
				{
					for (int32 ComponentIndex = 0; ComponentIndex < Targets[CharacterIndex].Components.Num(); ++ComponentIndex)
					{
						FComponentTarget& ComponentTarget = Targets[CharacterIndex].Components[ComponentIndex];
						if (!InsertedBindings.Contains(ComponentTarget.Binding))
						{
							continue;
						}
						ComponentTarget.bInsertsAttachments = true;
						UMovieScene3DAttachTrack* Track = MovieScene->FindTrack<UMovieScene3DAttachTrack>(ComponentTarget.Binding);
						if (!Track)
						{
							continue;
						}
						const FUSDAnimComponent& FileComponent = File.Characters[CharacterIndex].Components[ComponentIndex];
						// Only file attach sections in the source range whose parent resolves are imported, so only they take the range from the target's
						const bool bFileAttaches = Options.bImportAttachments && FileComponent.Tracks.ContainsByPredicate([this](const FUSDAnimTrack& FileTrack)
						{
							return FileTrack.Kind == EUSDAnimTrackKind::Attach && FileTrack.Sections.ContainsByPredicate([this](const FUSDAnimSection& FileSection)
							{
								return IsInSourceRange(FileSection) && CanResolveAttachParent(FileSection.Attach.Parent);
							});
						});
						bool bAttachedAtStart = false;
						const TArray<UMovieSceneSection*> Sections = Track->GetAllSections();
						for (UMovieSceneSection* Section : Sections)
						{
							if (!Section || CreatedSections.Contains(Section))
							{
								continue;
							}
							const TRange<FFrameNumber> Range = Section->GetRange();
							bAttachedAtStart |= Range.Contains(Times.Start);
							if (IsRangeMerge())
							{
								// Nothing moves; the file's attach sections take the range
								if (bFileAttaches && !IsBlendingMerge())
								{
									TakeOutOfImportRange(*Track, *Section);
								}
								continue;
							}
							UMovieSceneSection* Later = Section;
							if (bFileAttaches && Range.Contains(Times.Start) && (!Range.HasLowerBound() || Range.GetLowerBoundValue() < Times.Start))
							{
								Later = Section->SplitSection(SplitTime, false);
								if (!Later)
								{
									Warn(FString::Printf(TEXT("Attach section %s couldn't be split at the import frame, so it stays across the inserted range"), *Section->GetPathName()));
									continue;
								}
							}
							TRange<FFrameNumber> Moved = Later->GetRange();
							if (Moved.HasLowerBound() && (Moved.GetLowerBoundValue() > Times.Start || (bFileAttaches && Moved.GetLowerBoundValue() == Times.Start)))
							{
								Moved.SetLowerBoundValue(Moved.GetLowerBoundValue() + Times.Length);
							}
							if (Moved.HasUpperBound() && Moved.GetUpperBoundValue() > Times.Start)
							{
								Moved.SetUpperBoundValue(Moved.GetUpperBoundValue() + Times.Length);
							}
							if (Moved != Later->GetRange())
							{
								Later->Modify();
								Later->SetRange(Moved);
								Messages.Infos.Add(FString::Printf(TEXT("Attach section %s was moved with the inserted keys"), *Later->GetPathName()));
							}
						}
						const bool bAttachedAfter = Track->GetAllSections().ContainsByPredicate([this](UMovieSceneSection* AttachSection)
						{
							return AttachSection && !CreatedSections.Contains(AttachSection) && AttachSection->GetRange().Contains(Times.Start);
						});
						ComponentTarget.bLeavesAttachAtStart = bAttachedAtStart && !bAttachedAfter && !IsFileAttachedAt(FileComponent, Times.FileStart);
					}
				}
			}

			/** Replace: splits an existing attach section at the imported range's ends and removes the part inside, as Sequencer's Delete does. */
			void TakeOutOfImportRange(UMovieSceneTrack& Track, UMovieSceneSection& Section)
			{
				const FFrameNumber End = Times.Start + Times.Length;
				const TRange<FFrameNumber> Range = Section.GetRange();
				if (!Range.Overlaps(TRange<FFrameNumber>(Times.Start, End)))
				{
					return;
				}
				const FFrameRate TickResolution = MovieScene->GetTickResolution();
				UMovieSceneSection* Inside = &Section;
				if (!Range.HasLowerBound() || Range.GetLowerBoundValue() < Times.Start)
				{
					Inside = Section.SplitSection(FQualifiedFrameTime(FFrameTime(Times.Start), TickResolution), false);
				}
				const TRange<FFrameNumber> InsideRange = Inside ? Inside->GetRange() : TRange<FFrameNumber>::Empty();
				if (Inside && (!InsideRange.HasUpperBound() || InsideRange.GetUpperBoundValue() > End)
					&& !Inside->SplitSection(FQualifiedFrameTime(FFrameTime(End), TickResolution), false))
				{
					Inside = nullptr;
				}
				if (!Inside)
				{
					Warn(FString::Printf(TEXT("Attach section %s couldn't be split at the imported range's ends, so it stays across the range"), *Section.GetPathName()));
					return;
				}
				Track.Modify();
				Track.RemoveSection(*Inside);
				Messages.Infos.Add(FString::Printf(TEXT("The part of attach section %s inside the imported range was removed"), *Section.GetPathName()));
			}

			void ImportAttachSection(const FAttachTarget& AttachTarget)
			{
				if (AttachTarget.bKept)
				{
					return;
				}
				const FFileRef& Ref = AttachTarget.Ref;
				const FUSDAnimSection& FileSection = GetFileTrack(Ref).Sections[Ref.Section];
				const FUSDAnimAttach& Attach = FileSection.Attach;
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				const FString Label = AttachLabel(Attach);
				bool bWillCreate = false;
				FString Reason;
				const FGuid ParentBinding = ResolveAttachParent(Attach.Parent, bWillCreate, Reason);
				if (!ParentBinding.IsValid() && !(bPreview && bWillCreate))
				{
					Warn(FString::Printf(TEXT("%s isn't imported: %s"), *Label, *Reason));
					SetEntryStatus(AttachTarget.EntryIndex, EUSDAnimMatchStatus::Missing, Reason);
					return;
				}
				UMovieScene3DAttachTrack* Track = Cast<UMovieScene3DAttachTrack>(TrackTarget.Track);
				if (bPreview)
				{
					const bool bOutside = Times.bClipToRange
						&& TRange<FFrameNumber>::Intersection(ToTargetRange(FileSection), TRange<FFrameNumber>(Times.Start, Times.Start + Times.Length)).IsEmpty();
					SetEntryStatus(AttachTarget.EntryIndex, bOutside ? EUSDAnimMatchStatus::Skipped : EUSDAnimMatchStatus::WillCreate,
						bOutside ? FString(TEXT("outside the source range")) : FString());
					return;
				}
				if (!Track && IsBlendingMerge() && Options.bCreateMissingData)
				{
					EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;
					TrackTarget.Track = FindOrAddTrack(GetComponentTarget(Ref).Binding, UMovieScene3DAttachTrack::StaticClass(), TrackTarget.bCreated, Status);
					Track = Cast<UMovieScene3DAttachTrack>(TrackTarget.Track);
					if (Track && TrackTarget.bCreated)
					{
						Track->SetEvalDisabled(GetFileTrack(Ref).bEvalDisabled);
					}
				}
				if (!Track)
				{
					SetEntryStatus(AttachTarget.EntryIndex, EUSDAnimMatchStatus::Missing, TEXT("the binding has no Attach track"));
					return;
				}

				// Insert keeps the file's attach sections inside the inserted range, as it does the file's keys
				const bool bInsert = GetComponentTarget(Ref).bInsertsAttachments;
				// Merged into existing sections, or with a source range narrower than the export range, attach sections stay inside the imported range
				const bool bClip = bInsert || Times.bClipToRange;
				TRange<FFrameNumber> Range = ToTargetRange(FileSection);
				if (bClip)
				{
					Range = TRange<FFrameNumber>::Intersection(Range, TRange<FFrameNumber>(Times.Start, Times.Start + Times.Length));
					if (Range.IsEmpty())
					{
						const TCHAR* Outside = Times.bClipToRange ? TEXT("outside the source range") : TEXT("outside the inserted range");
						Messages.Infos.Add(FString::Printf(TEXT("%s is %s, so it isn't imported"), *Label, Outside));
						SetEntryStatus(AttachTarget.EntryIndex, EUSDAnimMatchStatus::Skipped, Outside);
						return;
					}
				}
				const FFrameNumber Start = Range.HasLowerBound() ? Range.GetLowerBoundValue() : Times.Start;
				const FFrameNumber End = Range.HasUpperBound() ? Range.GetUpperBoundValue() : Times.Start + Times.Length;
				Track->Modify();
				// As the attach track editor does without preservation: a section already there ends where the new one starts
				UMovieSceneSection* Existing = MovieSceneHelpers::FindSectionAtTime(Track->GetAllSections(), Start);
				if (Existing && !CreatedSections.Contains(Existing))
				{
					Existing->Modify();
					Existing->SetEndFrame(TRangeBound<FFrameNumber>::Exclusive(Start));
				}
				UMovieScene3DAttachSection* Section = Cast<UMovieScene3DAttachSection>(Track->AddConstraint(Start, FMath::Max(0, (End - Start).Value),
					Attach.Parent.SocketName.IsEmpty() ? NAME_None : FName(*Attach.Parent.SocketName),
					Attach.Parent.ComponentName.IsEmpty() ? NAME_None : FName(*Attach.Parent.ComponentName),
					UE::MovieScene::FRelativeObjectBindingID(ParentBinding)));
				if (!Section)
				{
					Warn(FString::Printf(TEXT("%s couldn't be added"), *Label));
					SetEntryStatus(AttachTarget.EntryIndex, EUSDAnimMatchStatus::Missing, TEXT("couldn't be added"));
					return;
				}
				CreatedSections.Add(Section);
				Section->AttachmentLocationRule = ToEngineAttachRule(Attach.AttachLocationRule);
				Section->AttachmentRotationRule = ToEngineAttachRule(Attach.AttachRotationRule);
				Section->AttachmentScaleRule = ToEngineAttachRule(Attach.AttachScaleRule);
				Section->DetachmentLocationRule = ToEngineDetachRule(Attach.DetachLocationRule);
				Section->DetachmentRotationRule = ToEngineDetachRule(Attach.DetachRotationRule);
				Section->DetachmentScaleRule = ToEngineDetachRule(Attach.DetachScaleRule);
				ApplyCreatedSection(*Track, *Section, FileSection, false);
				if (bClip)
				{
					Section->SetRange(Range);
				}
				SetEntryStatus(AttachTarget.EntryIndex, EUSDAnimMatchStatus::WillCreate);
			}

			// Global time warp

			void ImportGlobalTimeWarp()
			{
				if (!File.bHasGlobalTimeWarp)
				{
					return;
				}
				if (Options.GlobalTimeWarp == EUSDAnimGlobalTimeWarpImport::Ignore || !Options.bImportTimeWarps)
				{
					Messages.Infos.Add(TEXT("The file's global time warp isn't imported (Global Time Warp is Ignore, or time warps are off)."));
					return;
				}
				const FUSDAnimTimeWarp& TimeWarp = File.GlobalTimeWarp;
				if (TimeWarp.Type == EUSDAnimTimeWarpType::Unsupported)
				{
					Warn(FString::Printf(TEXT("The file's global '%s' time warp can't be recreated"), *TimeWarp.Variant));
					return;
				}
				AddEntry(0, TEXT("Global time warp"), EUSDAnimMatchStatus::WillCreate, TEXT("replaces the sequence's time warp track"));
				if (bPreview)
				{
					return;
				}

				if (UMovieSceneTimeWarpTrack* Existing = MovieScene->FindTrack<UMovieSceneTimeWarpTrack>())
				{
					MovieScene->RemoveTrack(*Existing);
				}
				// The steps of the time warp track editor's Add Time Warp Track
				UMovieSceneTimeWarpTrack* NewTrack = NewObject<UMovieSceneTimeWarpTrack>(MovieScene, NAME_None, RF_Transactional);
				UMovieSceneSection* NewSection = NewTrack->CreateNewSection();
				FMovieSceneTimeWarpVariant* Variant = NewSection ? NewSection->GetTimeWarp() : nullptr;
				if (!NewSection || !Variant)
				{
					Warn(TEXT("Couldn't create a time warp track for the file's global time warp"));
					return;
				}
				// The global time warp's section has no start, so its keys are sequence times
				SetTimeWarp(*NewSection, *Variant, TimeWarp, 0);
				NewTrack->UMovieSceneTrack::AddSection(*NewSection);
				MovieScene->AddGivenTrack(NewTrack);
				if (Sequencer.IsValid())
				{
					Sequencer->OnAddTrack(NewTrack, FGuid());
				}
			}

			// Masks and statuses, once constraints have decided which controls are keyed from baked data

			void FinalizeControls()
			{
				for (int32 CharacterIndex = 0; CharacterIndex < Targets.Num(); ++CharacterIndex)
				{
					for (int32 ComponentIndex = 0; ComponentIndex < Targets[CharacterIndex].Components.Num(); ++ComponentIndex)
					{
						FComponentTarget& ComponentTarget = Targets[CharacterIndex].Components[ComponentIndex];
						for (int32 TrackIndex = 0; TrackIndex < ComponentTarget.Tracks.Num(); ++TrackIndex)
						{
							FinalizeTrack(FFileRef{ CharacterIndex, ComponentIndex, TrackIndex });
						}
					}
				}
			}

			/** The move of a top-most control's value in its parent's space (K); unset when its keys can't take it exactly. */
			TOptional<FTransform> GetAnchorLocal(const FTrackTarget& TrackTarget, const FControlTarget& Target, const FString& FileControlName, const FUSDAnimControl& FileControl) const
			{
				const FTransform* OffsetGlobal = TrackTarget.OffsetGlobalsAtStart.Find(Target.Name);
				UMovieSceneControlRigParameterTrack* Track = Cast<UMovieSceneControlRigParameterTrack>(TrackTarget.Track);
				if (!OffsetGlobal || !Track || !TrackTarget.AnchorMove.IsSet())
				{
					return TOptional<FTransform>();
				}
				const FVector Scale = OffsetGlobal->GetScale3D();
				if (!FMath::IsNearlyEqual(Scale.X, Scale.Y, 1.e-4) || !FMath::IsNearlyEqual(Scale.X, Scale.Z, 1.e-4))
				{
					return TOptional<FTransform>();
				}
				FTransform Local = *OffsetGlobal * TrackTarget.AnchorMove.GetValue() * OffsetGlobal->Inverse();
				Local.SetScale3D(FVector::OneVector);
				const FQuat Rotation = Local.GetRotation().GetNormalized();
				const auto HasChannel = [&FileControl, &FileControlName](const TCHAR* Suffix)
				{
					return FileControl.Channels.ContainsByPredicate([&FileControlName, Suffix](const FUSDAnimChannel& Channel)
					{
						return ChannelSuffix(Channel.Name, FileControlName) == Suffix;
					});
				};
				const bool bHasLocation = Target.Type != ERigControlType::Rotator && Target.Type != ERigControlType::Scale;
				if (bHasLocation && (!HasChannel(TEXT("Location.X")) || !HasChannel(TEXT("Location.Y")) || !HasChannel(TEXT("Location.Z"))))
				{
					return TOptional<FTransform>();
				}
				// Euler keys take a turn only about Z, applied after the control's own rotation
				if (HasRotation(Target.Type) && !Rotation.Equals(FQuat::Identity, 1.e-6))
				{
					const TOptional<EEulerRotationOrder> Override = Track->GetControlRotationOrderOverride(Target.Name);
					const EEulerRotationOrder Order = OrderOrDefault(Override.IsSet() ? Override : Track->GetControlRotationOrderAssetDefault(Target.Name));
					const bool bAboutZ = FMath::Abs(Rotation.X) <= 1.e-6 && FMath::Abs(Rotation.Y) <= 1.e-6;
					const bool bZLast = Order == EEulerRotationOrder::XYZ || Order == EEulerRotationOrder::YXZ;
					if (!bAboutZ || !bZLast || (!HasChannel(TEXT("Rotation.Z")) && !HasChannel(TEXT("Rotation.Yaw"))))
					{
						return TOptional<FTransform>();
					}
				}
				return Local;
			}

			/** Whether a constraint holds the control at a file time after the import: one of the file's, or one of the target's own. */
			bool IsHeldAfterImport(const FControlTarget& Target, int32 FileTicks) const
			{
				bool bActive = false;
				for (const FMovieSceneConstraintChannel& Active : Target.FileHolds)
				{
					if (Active.Evaluate(FFrameTime(FileTicks), bActive) && bActive)
					{
						return true;
					}
				}
				const FFrameTime TargetTime(Times.ToTarget(FileTicks));
				for (const FMovieSceneConstraintChannel& Active : Target.TargetHolds)
				{
					if (Active.Evaluate(TargetTime, bActive) && bActive)
					{
						return true;
					}
				}
				return false;
			}

			/**
			 * Relative anchor: decides for each imported transform control of the track whether its keys are kept (its parent moves with the move),
			 * rewritten with the move in its parent's space, or keyed from baked data. The track isn't relative when one can't be keyed from baked data.
			 */
			void PlanAnchorMoves(const FFileRef& Ref)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				UMovieSceneControlRigParameterTrack* Track = Cast<UMovieSceneControlRigParameterTrack>(TrackTarget.Track);
				const URigHierarchy* Hierarchy = TrackTarget.ControlRig ? TrackTarget.ControlRig->GetHierarchy() : nullptr;
				if (!TrackTarget.AnchorMove.IsSet() || !Track || !Hierarchy)
				{
					return;
				}
				const UControlRig& ControlRig = *TrackTarget.ControlRig;
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				const FUSDAnimBakedRig* BakedRig = GetFileComponent(Ref).BakedRigs.FindByPredicate([&Ref](const FUSDAnimBakedRig& Candidate)
				{
					return Candidate.TrackIndex == Ref.Track;
				});
				TSet<FName> Imported;
				for (const TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					if (Pair.Value.IsImported())
					{
						Imported.Add(Pair.Value.Name);
					}
				}

				// The active channels of the constraints that hold each control after the import
				const TArray<UMovieSceneSection*>& TrackSections = Track->GetAllSections();
				UMovieSceneControlRigParameterSection* FirstSection = TrackSections.IsEmpty() ? nullptr : Cast<UMovieSceneControlRigParameterSection>(TrackSections[0]);
				for (TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					FControlTarget& Target = Pair.Value;
					Target.FileHolds.Reset();
					Target.TargetHolds.Reset();
					if (!Target.IsImported() || !IsTransformControl(Target.Type))
					{
						continue;
					}
					// The file's constraints on the control that the import makes or reuses
					for (const FConstraintPlan& Plan : ConstraintPlans)
					{
						const FUSDAnimTrack& PlanTrack = GetFileTrack(Plan.Ref);
						const bool bValid = &PlanTrack == &FileTrack && PlanTrack.Sections.IsValidIndex(Plan.Ref.Section)
							&& PlanTrack.Sections[Plan.Ref.Section].Constraints.IsValidIndex(Plan.Ref.Item);
						const FUSDAnimConstraint* FileConstraint = bValid ? &PlanTrack.Sections[Plan.Ref.Section].Constraints[Plan.Ref.Item] : nullptr;
						if (FileConstraint && Plan.Active && FileConstraint->Child.Kind == EUSDAnimTargetKind::Control && FileConstraint->Child.ControlName == Pair.Key)
						{
							CopyToChannel(*Plan.Active, Target.FileHolds.AddDefaulted_GetRef());
						}
					}
					if (!FirstSection)
					{
						continue;
					}
					for (const FConstraintAndActiveChannel& ConstraintChannel : FirstSection->GetConstraintsChannels())
					{
						const UTickableTransformConstraint* Constraint = Cast<UTickableTransformConstraint>(ConstraintChannel.GetConstraint().Get());
						const UTransformableControlHandle* Child = Constraint ? Cast<UTransformableControlHandle>(Constraint->ChildTRSHandle) : nullptr;
						if (!Child || Child->ControlName != Target.Name || Child->ControlRig.Get() != TrackTarget.ControlRig)
						{
							continue;
						}
						const bool bFileConstraint = ConstraintPlans.ContainsByPredicate([FirstSection, Constraint](const FConstraintPlan& Plan)
						{
							return Plan.Section == FirstSection && Plan.ConstraintID == Constraint->ConstraintID;
						});
						if (bFileConstraint)
						{
							continue;
						}
						// The channel's keys only, without its key event bindings, moved as Insert moves them
						FUSDAnimChannel Keys;
						CopyFromChannel(ConstraintChannel.ActiveChannel, Keys);
						FMovieSceneConstraintChannel& After = Target.TargetHolds.AddDefaulted_GetRef();
						CopyToChannel(Keys, After);
						if (Options.Merge == EUSDAnimImportMerge::Insert)
						{
							ShiftChannelKeys(After, Times.Start, Times.Length);
						}
					}
				}

				const auto GetControlAncestor = [Hierarchy](FName ControlName)
				{
					FRigElementKey Key = Hierarchy->GetDefaultParent(FRigElementKey(ControlName, ERigElementType::Control));
					while (Key.IsValid() && Key.Type != ERigElementType::Control)
					{
						Key = Hierarchy->GetDefaultParent(Key);
					}
					return Key.IsValid() ? Key.Name : FName(NAME_None);
				};
				// A space whose element isn't a control the import moves with the anchor
				const auto IsOffAnchor = [this, &ControlRig, &Imported](const FUSDAnimSpace& Space)
				{
					if (Space.Type == EUSDAnimSpaceType::Parent)
					{
						return false;
					}
					const FRigElementKey Element = Space.Type == EUSDAnimSpaceType::ControlRig ? ResolveElement(ControlRig, Space.ElementType, Space.ElementName) : FRigElementKey();
					return !Element.IsValid() || Element.Type != ERigElementType::Control || !Imported.Contains(Element.Name);
				};
				// A target space whose element isn't a control the import moves with the anchor
				const auto IsTargetSpaceOffAnchor = [&Imported](const FMovieSceneControlRigSpaceBaseKey& Key)
				{
					if (Key.SpaceType == EMovieSceneControlRigSpaceType::Parent)
					{
						return false;
					}
					return Key.SpaceType != EMovieSceneControlRigSpaceType::ControlRig || Key.ControlRigElement.Type != ERigElementType::Control
						|| !Imported.Contains(Key.ControlRigElement.Name);
				};
				const auto HasSpaceOffAnchor = [this, &IsOffAnchor](const FUSDAnimSpaceChannel& Channel)
				{
					if (IsOffAnchor(EvaluateFileSpace(Channel, Times.FileStart)))
					{
						return true;
					}
					for (int32 Index = 0; Index < Channel.Times.Num() && Index < Channel.Values.Num(); ++Index)
					{
						if (Times.IsInRange(Channel.Times[Index]) && IsOffAnchor(Channel.Values[Index]))
						{
							return true;
						}
					}
					return false;
				};

				TArray<FControlTarget*> ToBake;
				TArray<TPair<FControlTarget*, FTransform>> ToRewrite;
				const FUSDAnimSection* SpaceSection = FileTrack.Sections.IsEmpty() ? nullptr : &FileTrack.Sections[0];
				for (TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					FControlTarget& Target = Pair.Value;
					// Scale controls keep their keys
					if (!Target.IsImported() || !IsTransformControl(Target.Type) || Target.Type == ERigControlType::Scale || Target.bUseBaked
						|| !FileTrack.Sections.IsValidIndex(Target.FirstSectionIndex))
					{
						continue;
					}
					const FString& FileName = Pair.Key;
					const auto IsFileControl = [&FileName](const FUSDAnimControl& Control)
					{
						return Control.Name == FileName;
					};
					const FUSDAnimControl* SpaceControl = SpaceSection ? SpaceSection->Controls.FindByPredicate(IsFileControl) : nullptr;
					const FUSDAnimSpaceChannel* Spaces = SpaceControl && SpaceControl->bHasSpaceChannel ? &SpaceControl->SpaceChannel : nullptr;
					const FName Ancestor = GetControlAncestor(Target.Name);
					const bool bTargetSpaceOffAnchor = FirstSection && HasTargetSpaceInRange(*FirstSection, Target.Name, IsTargetSpaceOffAnchor);
					if ((Spaces && HasSpaceOffAnchor(*Spaces)) || bTargetSpaceOffAnchor || (!Ancestor.IsNone() && !Imported.Contains(Ancestor)))
					{
						ToBake.Add(&Target);
						continue;
					}
					if (!Ancestor.IsNone())
					{
						continue;
					}
					const FUSDAnimControl* FileControl = FileTrack.Sections[Target.FirstSectionIndex].Controls.FindByPredicate(IsFileControl);
					const bool bParentSpace = (!Spaces || !HasFileSpaceInRange(*Spaces)) && !(FirstSection && HasTargetSpaceInRange(*FirstSection, Target.Name));
					const TOptional<FTransform> Local = FileControl && bParentSpace ? GetAnchorLocal(TrackTarget, Target, FileName, *FileControl) : TOptional<FTransform>();
					if (Local.IsSet())
					{
						ToRewrite.Emplace(&Target, Local.GetValue());
					}
					else
					{
						ToBake.Add(&Target);
					}
				}

				// Every control the move needs from baked data must have it, so the rig doesn't come apart
				for (const FControlTarget* Target : ToBake)
				{
					const FString Missing = GetMissingBakedData(BakedRig, *Target);
					if (!Missing.IsEmpty())
					{
						SetTrackNotRelative(TrackTarget, FString::Printf(TEXT("%s of '%s'"), *TrackLabel(FileTrack), *GetFileComponent(Ref).Name),
							FString::Printf(TEXT("control '%s' would be keyed from baked data, but %s"), *Target->Name.ToString(), *Missing));
						return;
					}
				}
				for (FControlTarget* Target : ToBake)
				{
					UseBaked(BakedRig, *Target, TEXT("relative: keyed from baked data"));
				}
				for (const TPair<FControlTarget*, FTransform>& Rewrite : ToRewrite)
				{
					FControlTarget& Target = *Rewrite.Key;
					Target.bAnchorRewrite = true;
					Target.AnchorLocal = Rewrite.Value;
					Target.Detail = Target.Detail.IsEmpty() ? FString(TEXT("relative: moved")) : FString::Printf(TEXT("%s; relative: moved"), *Target.Detail);
				}
			}

			/** Relative anchor: copies of a rewritten control's file channels moved by its AnchorLocal, the location summed and the yaw turned; held keys stay. */
			const TArray<FUSDAnimChannel>& MakeAnchorChannels(const FUSDAnimSection& FileSection, const FUSDAnimControl& FileControl, const FControlTarget& Target)
			{
				TArray<FUSDAnimChannel>& Channels = *RelativeChannelSets.Add_GetRef(MakeUnique<TArray<FUSDAnimChannel>>(FileControl.Channels));
				const auto FindChannel = [&FileControl](const TCHAR* Suffix)
				{
					return FileControl.Channels.IndexOfByPredicate([&FileControl, Suffix](const FUSDAnimChannel& Channel)
					{
						return ChannelSuffix(Channel.Name, FileControl.Name) == Suffix;
					});
				};
				const auto IsKept = [this, &Target](int32 FileTicks)
				{
					return IsHeldAfterImport(Target, FileTicks);
				};
				// Additive sections hold changes, which turn with the move but don't take its translation
				const bool bAdditive = FileSection.BlendType == EMovieSceneBlendType::Additive;
				const FTransform& Local = Target.AnchorLocal;
				const int32 X = FindChannel(TEXT("Location.X"));
				const int32 Y = FindChannel(TEXT("Location.Y"));
				const int32 Z = FindChannel(TEXT("Location.Z"));
				if (X != INDEX_NONE && Y != INDEX_NONE && Z != INDEX_NONE)
				{
					const TArray<const FUSDAnimChannel*> In = { &FileControl.Channels[X], &FileControl.Channels[Y], &FileControl.Channels[Z] };
					TArray<FUSDAnimChannel> Out;
					Out.SetNum(3);
					MoveLocationChannels(In, Local.GetRotation(), bAdditive ? FVector::ZeroVector : Local.GetTranslation(), Times.FileTickResolution,
						BlendSettings.bLinearCubicInterpolation, IsKept, Out);
					Channels[X] = MoveTemp(Out[0]);
					Channels[Y] = MoveTemp(Out[1]);
					Channels[Z] = MoveTemp(Out[2]);
				}
				// Transform controls name their yaw channel Rotation.Z, Rotator controls Rotation.Yaw
				const int32 Yaw = FindChannel(TEXT("Rotation.Z")) != INDEX_NONE ? FindChannel(TEXT("Rotation.Z")) : FindChannel(TEXT("Rotation.Yaw"));
				const double Turn = FRotator(Local.GetRotation()).Yaw;
				if (!bAdditive && Yaw != INDEX_NONE && !FMath::IsNearlyZero(Turn, 1.e-4))
				{
					OffsetChannel(Channels[Yaw], Turn, IsKept);
				}
				return Channels;
			}

			void FinalizeTrack(const FFileRef& Ref)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				PlanAnchorMoves(Ref);
				if (!bPreview)
				{
					PlaceBakedKeys(Ref);
				}
				if (TrackTarget.bUseBaked && !TrackTarget.BlendReason.IsEmpty())
				{
					SetEntryStatus(TrackTarget.EntryIndex, EUSDAnimMatchStatus::UsesBaked, TrackTarget.BlendReason);
				}
				else if (TrackTarget.bUseBaked && Result.Match.Entries.IsValidIndex(TrackTarget.EntryIndex))
				{
					Result.Match.Entries[TrackTarget.EntryIndex].Detail = TEXT("its first section is keyed from baked transforms");
				}
				if (!TrackTarget.AnchorDetail.IsEmpty())
				{
					AppendEntryDetail(TrackTarget.EntryIndex, TrackTarget.AnchorDetail);
				}
				for (TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					const FControlTarget& Target = Pair.Value;
					for (const int32 EntryIndex : Target.EntryIndices)
					{
						FUSDAnimMatchEntry& Entry = Result.Match.Entries[EntryIndex];
						Entry.Status = Target.bUseBaked ? EUSDAnimMatchStatus::UsesBaked : Target.Status;
						Entry.Detail = Target.bUseBaked ? FString::Join(Target.BakeReasons, TEXT("; ")) : Target.Detail;
					}
				}
				if (bPreview || !TrackTarget.ControlRig)
				{
					return;
				}

				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				for (int32 SectionIndex = 0; SectionIndex < TrackTarget.Sections.Num(); ++SectionIndex)
				{
					UMovieSceneControlRigParameterSection* Section = Cast<UMovieSceneControlRigParameterSection>(TrackTarget.Sections[SectionIndex].Section);
					if (!Section)
					{
						continue;
					}
					TSet<FName> Present;
					for (const FUSDAnimControl& FileControl : FileTrack.Sections[SectionIndex].Controls)
					{
						const FControlTarget* Target = TrackTarget.Controls.Find(FileControl.Name);
						if (Target && Target->IsImported() && (!Target->bUseBaked || Target->FirstSectionIndex == SectionIndex))
						{
							Present.Add(Target->Name);
						}
					}
					const bool bCreated = TrackTarget.Sections[SectionIndex].bCreated;
					TArray<FName> ControlNames;
					Section->ControlChannelMap.GetKeys(ControlNames);
					for (const FName& ControlName : ControlNames)
					{
						const bool bPresent = Present.Contains(ControlName);
						// Sections the import creates hold only the file's controls; existing ones gain them
						if ((bCreated || bPresent) && Section->GetControlNameMask(ControlName) != bPresent)
						{
							Section->SetControlNameMask(ControlName, bPresent, false);
						}
					}
					SectionsToReconstruct.Add(Section);
				}
			}

			/**
			 * Moves the baked keys of a control whose first file section has no target section to the next of its file sections that has one,
			 * and warns about baked controls and components left with none.
			 */
			void PlaceBakedKeys(const FFileRef& Ref)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Ref);
				const FUSDAnimTrack& FileTrack = GetFileTrack(Ref);
				const auto HasTargetSection = [&TrackTarget](int32 SectionIndex)
				{
					return TrackTarget.Sections.IsValidIndex(SectionIndex) && TrackTarget.Sections[SectionIndex].Section != nullptr;
				};
				if (TrackTarget.bUseBaked && !HasTargetSection(0))
				{
					Warn(FString::Printf(TEXT("%s should be keyed from baked transforms, but its first section has no section to go into, so it gets no baked keys"), *TrackLabel(FileTrack)));
				}
				for (TPair<FString, FControlTarget>& Pair : TrackTarget.Controls)
				{
					FControlTarget& Target = Pair.Value;
					if (!Target.bUseBaked || !Target.IsImported() || HasTargetSection(Target.FirstSectionIndex))
					{
						continue;
					}
					int32 SectionIndex = Target.FirstSectionIndex + 1;
					for (; SectionIndex < FileTrack.Sections.Num(); ++SectionIndex)
					{
						const bool bHasControl = FileTrack.Sections[SectionIndex].Controls.ContainsByPredicate([&Pair](const FUSDAnimControl& FileControl)
						{
							return FileControl.Name == Pair.Key;
						});
						if (bHasControl && HasTargetSection(SectionIndex))
						{
							break;
						}
					}
					if (SectionIndex < FileTrack.Sections.Num())
					{
						Target.FirstSectionIndex = SectionIndex;
					}
					else
					{
						Warn(FString::Printf(TEXT("Control '%s' should be keyed from its baked data, but none of its sections has a section to go into, so it gets no keys"), *Target.Name.ToString()));
					}
				}
			}

			void ReconstructSections()
			{
				for (UMovieSceneControlRigParameterSection* Section : SectionsToReconstruct)
				{
					Section->ReconstructChannelProxy();
				}
			}

			// Keys

			/** Plans a channel's keys; in a blending merge, a curve of an existing section is noted with its keys from before the import. */
			void AddKeyTask(FMovieSceneChannel* Channel, EKeyTaskType Type, const FUSDAnimChannel* FileChannel, bool bReplace, bool bRotation = false)
			{
				if (!Channel || CoveredChannels.Contains(Channel))
				{
					return;
				}
				CoveredChannels.Add(Channel);
				FKeyTask& Task = KeyTasks.Add_GetRef({ Channel, Type, FileChannel, nullptr, bReplace });
				if (IsBlendingMerge() && !bReplace && (Type == EKeyTaskType::Float || Type == EKeyTaskType::Double))
				{
					FBlendChannel& Blend = BlendChannels.AddDefaulted_GetRef();
					Blend.Channel = Channel;
					Blend.bDouble = Type == EKeyTaskType::Double;
					Blend.bRotation = bRotation;
					if (Blend.bDouble)
					{
						CopyFromChannel(*static_cast<FMovieSceneDoubleChannel*>(Channel), Blend.Current);
					}
					else
					{
						CopyFromChannel(*static_cast<FMovieSceneFloatChannel*>(Channel), Blend.Current);
					}
					Task.BlendIndex = BlendChannels.Num() - 1;
				}
			}

			/**
			 * Pairs the target channels of one type with file channels by name, then by position, and plans their keys. RotationOffsets has bit n set
			 * when the channel at FirstChannel + n is a rotation in degrees.
			 */
			template<typename ChannelType>
			void AddMatchedTasks(const FMovieSceneChannelProxy& Proxy, int32 FirstChannel, int32 NumChannels, const FString& TargetControl, const FString& FileControl,
				const TArray<FUSDAnimChannel>& FileChannels, EUSDAnimChannelType FileType, EKeyTaskType Type, bool bReplace, uint32 RotationOffsets)
			{
				const TArrayView<ChannelType*> Channels = Proxy.GetChannels<ChannelType>();
				const TArrayView<const FMovieSceneChannelMetaData> MetaData = Proxy.GetMetaData<ChannelType>();
				for (int32 Offset = 0; Offset < NumChannels; ++Offset)
				{
					const int32 ChannelIndex = FirstChannel + Offset;
					if (!Channels.IsValidIndex(ChannelIndex) || !MetaData.IsValidIndex(ChannelIndex))
					{
						continue;
					}
					const FString Suffix = ChannelSuffix(MetaData[ChannelIndex].Name.ToString(), TargetControl);
					const FUSDAnimChannel* FileChannel = FileChannels.FindByPredicate([&Suffix, &FileControl, FileType](const FUSDAnimChannel& Candidate)
					{
						return Candidate.Type == FileType && ChannelSuffix(Candidate.Name, FileControl) == Suffix;
					});
					if (!FileChannel && FileChannels.Num() == NumChannels && FileChannels[Offset].Type == FileType)
					{
						FileChannel = &FileChannels[Offset];
					}
					if (FileChannel)
					{
						AddKeyTask(Channels[ChannelIndex], Type, FileChannel, bReplace, (RotationOffsets & (1u << Offset)) != 0);
					}
				}
			}

			void AddControlTasks(UMovieSceneControlRigParameterSection& Section, const UControlRig& ControlRig, const FControlTarget& Target, const FUSDAnimControl& FileControl, bool bReplace,
				const TArray<FUSDAnimChannel>* FileChannels = nullptr)
			{
				// Builds ControlChannelMap if the channel proxy has not been cached yet
				const FMovieSceneChannelProxy& Proxy = Section.GetChannelProxy();
				const FChannelMapInfo* ChannelInfo = Section.ControlChannelMap.Find(Target.Name);
				if (!ChannelInfo)
				{
					Warn(FString::Printf(TEXT("Control '%s' has no channels in %s"), *Target.Name.ToString(), *Section.GetPathName()));
					return;
				}
				const FString TargetName = Target.Name.ToString();
				const TArray<FUSDAnimChannel>& FileChannelSet = FileChannels ? *FileChannels : FileControl.Channels;
				switch (Target.Type)
				{
				case ERigControlType::Bool:
					AddMatchedTasks<FMovieSceneBoolChannel>(Proxy, ChannelInfo->ChannelIndex, 1, TargetName, FileControl.Name, FileChannelSet, EUSDAnimChannelType::Bool, EKeyTaskType::Bool, bReplace, 0u);
					break;
				case ERigControlType::Integer:
					if (Target.bEnum)
					{
						AddMatchedTasks<FMovieSceneByteChannel>(Proxy, ChannelInfo->ChannelIndex, 1, TargetName, FileControl.Name, FileChannelSet, EUSDAnimChannelType::Byte, EKeyTaskType::Byte, bReplace, 0u);
					}
					else
					{
						AddMatchedTasks<FMovieSceneIntegerChannel>(Proxy, ChannelInfo->ChannelIndex, 1, TargetName, FileControl.Name, FileChannelSet, EUSDAnimChannelType::Integer, EKeyTaskType::Integer, bReplace, 0u);
					}
					break;
				default:
				{
					const int32 NumFloatChannels = FControlRigSequencerHelpers::GetInfoAndNumFloatChannels(&ControlRig, Target.Name, &Section).Value;
					AddMatchedTasks<FMovieSceneFloatChannel>(Proxy, ChannelInfo->ChannelIndex, NumFloatChannels, TargetName, FileControl.Name, FileChannelSet, EUSDAnimChannelType::Float, EKeyTaskType::Float, bReplace, GetRotationOffsets(Target.Type));
					break;
				}
				}
			}

			/** A file channel made from baked values, keyed linearly at the baked samples that are kept. */
			const FUSDAnimChannel* MakeBakedChannel(const FUSDAnimBakedControl& Baked, bool bY, EUSDAnimChannelType Type)
			{
				FUSDAnimChannel& Channel = *SyntheticChannels.Add_GetRef(MakeUnique<FUSDAnimChannel>());
				Channel.Type = Type;
				if (Baked.Values.IsEmpty())
				{
					return &Channel;
				}
				for (const int32 Sample : GetKeptSamples())
				{
					// A value that doesn't change is read as one value, which holds for every sample
					const FVector2D& Value = Baked.Values[FMath::Clamp(Sample, 0, Baked.Values.Num() - 1)];
					Channel.Times.Add(File.Header.GetBakeTime(Sample).RoundToFrame().Value);
					Channel.Values.Add(bY ? Value.Y : Value.X);
					if (Channel.IsCurve())
					{
						Channel.InterpModes.Add(static_cast<uint8>(RCIM_Linear));
						Channel.TangentModes.Add(static_cast<uint8>(RCTM_Auto));
						Channel.TangentWeightModes.Add(static_cast<uint8>(RCTWM_WeightedNone));
						Channel.ArriveTangents.Add(0.0f);
						Channel.LeaveTangents.Add(0.0f);
						Channel.ArriveTangentWeights.Add(0.0f);
						Channel.LeaveTangentWeights.Add(0.0f);
					}
				}
				return &Channel;
			}

			/** Plans the keys of a value control from its baked values. */
			void AddBakedValueTasks(UMovieSceneControlRigParameterSection& Section, const UControlRig& ControlRig, const FControlTarget& Target, bool bReplace)
			{
				switch (Target.Type)
				{
				case ERigControlType::Bool:
					for (FMovieSceneBoolChannel* Channel : FControlRigSequencerHelpers::GetBoolChannels(&ControlRig, Target.Name, &Section))
					{
						AddKeyTask(Channel, EKeyTaskType::Bool, MakeBakedChannel(*Target.Baked, false, EUSDAnimChannelType::Bool), bReplace);
					}
					break;
				case ERigControlType::Integer:
					for (FMovieSceneByteChannel* Channel : FControlRigSequencerHelpers::GetByteChannels(&ControlRig, Target.Name, &Section))
					{
						AddKeyTask(Channel, EKeyTaskType::Byte, MakeBakedChannel(*Target.Baked, false, EUSDAnimChannelType::Byte), bReplace);
					}
					for (FMovieSceneIntegerChannel* Channel : FControlRigSequencerHelpers::GetIntegerChannels(&ControlRig, Target.Name, &Section))
					{
						AddKeyTask(Channel, EKeyTaskType::Integer, MakeBakedChannel(*Target.Baked, false, EUSDAnimChannelType::Integer), bReplace);
					}
					break;
				default:
				{
					const TArrayView<FMovieSceneFloatChannel*> Channels = FControlRigSequencerHelpers::GetFloatChannels(&ControlRig, Target.Name, &Section);
					for (int32 Index = 0; Index < Channels.Num() && Index < 2; ++Index)
					{
						AddKeyTask(Channels[Index], EKeyTaskType::Float, MakeBakedChannel(*Target.Baked, Index == 1, EUSDAnimChannelType::Float), bReplace);
					}
					BakedValueSections.Add({ &Section, TPair<const UControlRig*, FName>(&ControlRig, Target.Name) });
					break;
				}
				}
				++Result.NumBakedControls;
			}

			void BuildRigSectionTasks(const FSectionKeysPlan& Plan)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Plan.Ref);
				UMovieSceneControlRigParameterSection* Section = Cast<UMovieSceneControlRigParameterSection>(Plan.Section);
				const UControlRig* ControlRig = TrackTarget.ControlRig;
				if (!Section || !ControlRig)
				{
					return;
				}
				const FUSDAnimSection& FileSection = GetFileTrack(Plan.Ref).Sections[Plan.Ref.Section];
				// A blending merge keeps an existing section's weight
				if (FileSection.bHasWeight && (Plan.bReplace || !IsBlendingMerge()))
				{
					AddKeyTask(&Section->Weight, EKeyTaskType::Float, &FileSection.Weight, Plan.bReplace);
				}
				for (const FUSDAnimControl& FileControl : FileSection.Controls)
				{
					const FControlTarget* Target = TrackTarget.Controls.Find(FileControl.Name);
					if (!Target || !Target->IsImported())
					{
						continue;
					}
					if (!Target->bUseBaked)
					{
						AddControlTasks(*Section, *ControlRig, *Target, FileControl, Plan.bReplace, Target->bAnchorRewrite ? &MakeAnchorChannels(FileSection, FileControl, *Target) : nullptr);
					}
					else if (Target->FirstSectionIndex == Plan.Ref.Section)
					{
						if (IsTransformControl(Target->Type))
						{
							BakedControls.Add({ Section, Target, Plan.Ref });
						}
						else
						{
							AddBakedValueTasks(*Section, *ControlRig, *Target, Plan.bReplace);
						}
					}
				}
			}

			void BuildTransformSectionTasks(const FSectionKeysPlan& Plan)
			{
				FTrackTarget& TrackTarget = GetTrackTarget(Plan.Ref);
				UMovieScene3DTransformSection* Section = Cast<UMovieScene3DTransformSection>(Plan.Section);
				// A component a blending merge can't blend keeps its existing sections' keys
				if (!Section || (TrackTarget.bBlendSkipped && !Plan.bReplace))
				{
					return;
				}
				const FUSDAnimSection& FileSection = GetFileTrack(Plan.Ref).Sections[Plan.Ref.Section];
				// A blending merge keeps an existing section's weight
				if (FileSection.bHasWeight && (Plan.bReplace || !IsBlendingMerge()))
				{
					AddKeyTask(Section->GetWeightChannel(), EKeyTaskType::Float, &FileSection.Weight, Plan.bReplace);
				}
				// The target's values at the import frame, from before the keys change
				const TArray<double> RelativeTargetValues = IsRelativeSection(Plan.Ref, Plan.Ref.Section) ? GetRelativeTargetValues(Plan.Ref, *Section, Plan.bReplace) : TArray<double>();
				// Baked data keys the first section only, which already holds the whole evaluated transform
				if (TrackTarget.bUseBaked)
				{
					if (Plan.Ref.Section == 0)
					{
						BakedComponents.Add({ Section, TrackTarget.BakedTransforms, RelativeTargetValues, &FileSection });
					}
					return;
				}
				const FMovieSceneChannelProxy& Proxy = Section->GetChannelProxy();
				const int32 NumChannels = Proxy.GetChannels<FMovieSceneDoubleChannel>().Num();
				const TArray<FUSDAnimChannel>& FileChannels = RelativeTargetValues.IsEmpty() ? FileSection.Channels : MakeRelativeChannels(Plan.Ref, FileSection.Channels, Proxy, RelativeTargetValues);
				AddMatchedTasks<FMovieSceneDoubleChannel>(Proxy, 0, NumChannels, FString(), FString(), FileChannels, EUSDAnimChannelType::Double, EKeyTaskType::Double, Plan.bReplace, GetRotationOffsets(ERigControlType::Transform));
			}

			/** Whether Import Relative moves this file section's keys: the first section of an actor root's Transform track, when it is Absolute. */
			bool IsRelativeSection(const FFileRef& Ref, int32 SectionIndex)
			{
				return SectionIndex == 0 && !GetTrackTarget(Ref).RelativeRootValues.IsEmpty()
					&& GetFileTrack(Ref).Sections[SectionIndex].BlendType == EMovieSceneBlendType::Absolute;
			}

			/**
			 * The target's channel values at the import frame, in the space its keys have there after the import: the section's own value; its value just before
			 * the frame where a constraint of its own holds on across the gap; or its evaluated transform where the import lets go of a constraint or attach section.
			 */
			TArray<double> GetRelativeTargetValues(const FFileRef& Ref, UMovieScene3DTransformSection& Section, bool bCreated) const
			{
				const FCharacterTarget& CharacterTarget = Targets[Ref.Character];
				const FComponentTarget& ComponentTarget = CharacterTarget.Components[Ref.Component];
				const bool bLeavesAttach = ComponentTarget.bLeavesAttachAtStart;
				TArray<double> Values = bLeavesAttach ? CharacterTarget.WorldStartValues : ComponentTarget.Tracks[Ref.Track].RelativeRootValues;
				if (bCreated)
				{
					return Values;
				}
				// The channels the section's constraints hold at the import frame, before the import and after it
				uint32 HeldBefore = 0;
				uint32 HeldAfter = 0;
				uint32 HeldThrough = 0;
				for (const FConstraintAndActiveChannel& ConstraintChannel : Section.GetConstraintsChannels())
				{
					const UTickableTransformConstraint* Constraint = Cast<UTickableTransformConstraint>(ConstraintChannel.GetConstraint().Get());
					if (!Constraint)
					{
						continue;
					}
					bool bActive = false;
					const bool bBefore = ConstraintChannel.ActiveChannel.Evaluate(FFrameTime(Times.Start), bActive) && bActive;
					const bool bAfter = IsActiveAfterImport(Section, ConstraintChannel, Constraint->ConstraintID);
					const uint32 Held = GetParentSpaceChannels(*Constraint);
					HeldBefore |= bBefore ? Held : 0u;
					HeldAfter |= bAfter ? Held : 0u;
					HeldThrough |= bBefore && bAfter ? Held : 0u;
				}
				const TArrayView<FMovieSceneDoubleChannel*> Channels = Section.GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>();
				for (int32 Index = 0; Index < Values.Num() && Index < Channels.Num(); ++Index)
				{
					const uint32 Bit = 1u << Index;
					if ((HeldAfter & Bit) == 0 && (bLeavesAttach || (HeldBefore & Bit) != 0))
					{
						continue;
					}
					const FFrameTime Time = (HeldAfter & ~HeldThrough & Bit) != 0 ? FFrameTime(Times.Start - 1) : FFrameTime(Times.Start);
					const FMovieSceneDoubleChannel* Channel = Channels[Index];
					double Value = 0.0;
					if (Channel && (Channel->GetNumKeys() > 0 || Channel->GetDefault().IsSet()) && Channel->Evaluate(Time, Value))
					{
						Values[Index] = Value;
					}
				}
				return Values;
			}

			/** A section constraint's active state at the import frame once the import's keys are in: the file's where the import keys it, else what holds from before the frame. */
			bool IsActiveAfterImport(const UMovieSceneSection& Section, const FConstraintAndActiveChannel& ConstraintChannel, const FGuid& ConstraintID) const
			{
				// The channel's keys and default only, without its key event bindings
				FUSDAnimChannel Keys;
				CopyFromChannel(ConstraintChannel.ActiveChannel, Keys);
				FMovieSceneConstraintChannel After;
				CopyToChannel(Keys, After);
				const FConstraintPlan* Plan = ConstraintPlans.FindByPredicate([&Section, &ConstraintID](const FConstraintPlan& Candidate)
				{
					return Candidate.Section == &Section && Candidate.ConstraintID == ConstraintID;
				});
				if (!Plan)
				{
					// Replace doesn't touch a constraint the file doesn't have
					if (Options.Merge == EUSDAnimImportMerge::Insert)
					{
						ShiftChannelKeys(After, Times.Start, Times.Length);
					}
				}
				else
				{
					MergeKeys(*Plan->Active, After, Plan->bReplace);
				}
				bool bActive = false;
				return After.Evaluate(FFrameTime(Times.Start), bActive) && bActive;
			}

			/** Whether an Import Relative channel's keys are offsets from a parent at a file time: under an active constraint that keys it, or an attach section. */
			bool IsInParentSpace(const FFileRef& Ref, int32 ChannelIndex, int32 FileTicks)
			{
				for (const FParentSpaceConstraint& Constraint : GetTrackTarget(Ref).ParentSpaceConstraints)
				{
					bool bActive = false;
					if ((Constraint.Channels & (1u << ChannelIndex)) != 0 && Constraint.Active.Evaluate(FFrameTime(FileTicks), bActive) && bActive)
					{
						return true;
					}
				}
				return IsFileAttachedAt(GetFileComponent(Ref), FileTicks);
			}

			/**
			 * Copies of a Transform section's file channels, each with its keys and default moved by the target's value minus the file's value at its export start.
			 * Keys in a parent's space stay, and a channel in one at the export start doesn't move.
			 */
			const TArray<FUSDAnimChannel>& MakeRelativeChannels(const FFileRef& Ref, const TArray<FUSDAnimChannel>& FileChannels, const FMovieSceneChannelProxy& Proxy, const TArray<double>& TargetValues)
			{
				TArray<FUSDAnimChannel>& Channels = *RelativeChannelSets.Add_GetRef(MakeUnique<TArray<FUSDAnimChannel>>(FileChannels));
				const TArrayView<const FMovieSceneChannelMetaData> MetaData = Proxy.GetMetaData<FMovieSceneDoubleChannel>();
				for (int32 FileIndex = 0; FileIndex < Channels.Num(); ++FileIndex)
				{
					FUSDAnimChannel& Channel = Channels[FileIndex];
					// The target channel pairs as AddMatchedTasks pairs them: by name, else by position
					int32 TargetIndex = INDEX_NONE;
					for (int32 Index = 0; Index < MetaData.Num() && TargetIndex == INDEX_NONE; ++Index)
					{
						if (ChannelSuffix(MetaData[Index].Name.ToString(), FString()) == ChannelSuffix(Channel.Name, FString()))
						{
							TargetIndex = Index;
						}
					}
					if (TargetIndex == INDEX_NONE && Channels.Num() == MetaData.Num())
					{
						TargetIndex = FileIndex;
					}
					double FileValue = 0.0;
					if (!TargetValues.IsValidIndex(TargetIndex) || IsInParentSpace(Ref, TargetIndex, Times.FileStart) || !EvaluateFileCurve(Channel, Times.FileTickResolution, Times.FileStart, FileValue))
					{
						continue;
					}
					const double Offset = TargetValues[TargetIndex] - FileValue;
					for (int32 KeyIndex = 0; KeyIndex < Channel.NumKeys(); ++KeyIndex)
					{
						if (!IsInParentSpace(Ref, TargetIndex, Channel.Times[KeyIndex]))
						{
							Channel.Values[KeyIndex] += Offset;
						}
					}
					if (Channel.bHasDefaultValue)
					{
						Channel.DefaultValue += Offset;
					}
				}
				return Channels;
			}

			void BuildSpaceTasks()
			{
				for (const TUniquePtr<FSpacePlan>& Plan : SpacePlans)
				{
					const FControlTarget* Target = GetTrackTarget(Plan->Track).Controls.Find(Plan->FileControlName);
					FSpaceControlNameAndChannel* Space = Plan->Section->GetSpaceChannel(Plan->ControlName);
					if (!Target || Target->bUseBaked || !Space || CoveredChannels.Contains(&Space->SpaceCurve))
					{
						continue;
					}
					CoveredChannels.Add(&Space->SpaceCurve);
					KeyTasks.Add({ &Space->SpaceCurve, EKeyTaskType::Space, nullptr, Plan.Get(), Plan->bReplace });
				}
			}

			void BuildConstraintTasks()
			{
				for (const FConstraintPlan& Plan : ConstraintPlans)
				{
					IMovieSceneConstrainedSection* ConstrainedSection = Cast<IMovieSceneConstrainedSection>(Plan.Section);
					FConstraintAndActiveChannel* Channel = ConstrainedSection ? ConstrainedSection->GetConstraintChannel(Plan.ConstraintID) : nullptr;
					if (Channel)
					{
						AddKeyTask(&Channel->ActiveChannel, EKeyTaskType::Constraint, Plan.Active, Plan.bReplace);
					}
				}
			}

			/** With Insert, every other channel of an existing section that receives data only moves its keys; with Replace and Additive it isn't touched. */
			void BuildShiftTasks()
			{
				if (IsRangeMerge())
				{
					return;
				}
				// Channels of these types move their key times in their data, without key events; others go through SetKeyTimes. Sequencer's
				// key events and the handlers bound to them stay as they are for every other edit
				const TMap<FName, EKeyTaskType> ShiftTypes = {
					{ FMovieSceneFloatChannel::StaticStruct()->GetFName(), EKeyTaskType::ShiftFloat },
					{ FMovieSceneDoubleChannel::StaticStruct()->GetFName(), EKeyTaskType::ShiftDouble },
					{ FMovieSceneTimeWarpChannel::StaticStruct()->GetFName(), EKeyTaskType::ShiftDouble },
					{ FMovieSceneBoolChannel::StaticStruct()->GetFName(), EKeyTaskType::ShiftBool },
					{ FMovieSceneConstraintChannel::StaticStruct()->GetFName(), EKeyTaskType::ShiftBool },
					{ FMovieSceneByteChannel::StaticStruct()->GetFName(), EKeyTaskType::ShiftByte },
					{ FMovieSceneIntegerChannel::StaticStruct()->GetFName(), EKeyTaskType::ShiftInteger },
					{ FMovieSceneControlRigSpaceChannel::StaticStruct()->GetFName(), EKeyTaskType::ShiftSpace } };
				for (const TPair<UMovieSceneSection*, TRange<FFrameNumber>>& Pair : PendingRanges)
				{
					for (const FMovieSceneChannelEntry& Entry : Pair.Key->GetChannelProxy().GetAllEntries())
					{
						const EKeyTaskType* KnownType = ShiftTypes.Find(Entry.GetChannelTypeName());
						const EKeyTaskType Type = KnownType ? *KnownType : EKeyTaskType::Shift;
						const TArrayView<FMovieSceneChannel* const> Channels = Entry.GetChannels();
						const TArrayView<const FMovieSceneChannelMetaData> MetaData = Entry.GetMetaData();
						for (int32 Index = 0; Index < Channels.Num(); ++Index)
						{
							FMovieSceneChannel* Channel = Channels[Index];
							if (Channel && !CoveredChannels.Contains(Channel))
							{
								CoveredChannels.Add(Channel);
								FKeyTask& Task = KeyTasks.Add_GetRef({ Channel, Type, nullptr, nullptr, false });
								if (MetaData.IsValidIndex(Index) && MetaData[Index].bRelativeToSection)
								{
									Task.RelativeSection = Pair.Key;
								}
							}
						}
					}
				}
			}

			/** Moves a space channel's keys at or after the import frame later by the inserted length, in its data, without key events. */
			void ShiftSpaceKeys(FMovieSceneControlRigSpaceChannel& Channel) const
			{
				TMovieSceneChannelData<FMovieSceneControlRigSpaceBaseKey> Data = Channel.GetData();
				for (FFrameNumber& KeyTime : Data.GetTimes())
				{
					if (KeyTime >= Times.Start)
					{
						KeyTime += Times.Length;
					}
				}
			}

			int32 ImportSpaceKeys(const FSpacePlan& Plan, FMovieSceneControlRigSpaceChannel& Channel, bool bReplace) const
			{
				const auto ToKey = [&Plan](const FUSDAnimSpace& Space)
				{
					FMovieSceneControlRigSpaceBaseKey Key;
					switch (Space.Type)
					{
					case EUSDAnimSpaceType::World:
						Key.SpaceType = EMovieSceneControlRigSpaceType::World;
						break;
					case EUSDAnimSpaceType::ControlRig:
						Key.SpaceType = EMovieSceneControlRigSpaceType::ControlRig;
						Key.ControlRigElement = Plan.Elements.FindRef(SpaceKey(Space));
						break;
					default:
						Key.SpaceType = EMovieSceneControlRigSpaceType::Parent;
						break;
					}
					return Key;
				};
				const FUSDAnimSpaceChannel& FileChannel = *Plan.FileChannel;
				TMovieSceneChannelData<FMovieSceneControlRigSpaceBaseKey> Data = Channel.GetData();
				const FFrameNumber End = Times.Start + Times.Length;

				TOptional<FMovieSceneControlRigSpaceBaseKey> EndKey;
				FMovieSceneControlRigSpaceBaseKey ValueAtStart;
				const bool bReplaceRange = !bReplace && IsRangeMerge();
				if (bReplace)
				{
					Data.Reset();
				}
				else if (bReplaceRange)
				{
					// The channel goes back to its own space where the range ends
					Channel.Evaluate(FFrameTime(Times.Start), ValueAtStart);
					FMovieSceneControlRigSpaceBaseKey ValueAtEnd;
					Channel.Evaluate(FFrameTime(End), ValueAtEnd);
					if (Data.FindKey(End) == INDEX_NONE)
					{
						EndKey = ValueAtEnd;
					}
				}
				else
				{
					// Only the inserted range gets keys: unlike the space picker, the import keys nothing at the playback start
					Channel.Evaluate(FFrameTime(Times.Start), ValueAtStart);
					if (Data.FindKey(Times.Start) == INDEX_NONE)
					{
						EndKey = ValueAtStart;
					}
					ShiftSpaceKeys(Channel);
				}

				TArray<FFrameNumber> KeyTimes;
				TArray<FMovieSceneControlRigSpaceBaseKey> Keys;
				int32 NumDropped = 0;
				// A created channel takes every key, unless a source range narrower than the export range clips it
				const bool bOnlyInRange = !bReplace || Times.bClipToRange;
				for (int32 Index = 0; Index < FileChannel.Times.Num() && Index < FileChannel.Values.Num(); ++Index)
				{
					if (bOnlyInRange && !Times.IsInRange(FileChannel.Times[Index]))
					{
						continue;
					}
					const FFrameNumber Time = Times.ToTarget(FileChannel.Times[Index]);
					if (bOnlyInRange && !Times.IsKeptByFit(Time))
					{
						continue;
					}
					if (!KeyTimes.IsEmpty() && KeyTimes.Last() >= Time)
					{
						++NumDropped;
						continue;
					}
					KeyTimes.Add(Time);
					Keys.Add(ToKey(FileChannel.Values[Index]));
				}
				if (bOnlyInRange && (KeyTimes.IsEmpty() || KeyTimes[0] != Times.Start))
				{
					const FMovieSceneControlRigSpaceBaseKey FileValue = ToKey(EvaluateFileSpace(FileChannel, Times.FileStart));
					if (!FileChannel.Times.IsEmpty() || FileValue != ValueAtStart)
					{
						KeyTimes.Insert(Times.Start, 0);
						Keys.Insert(FileValue, 0);
					}
				}
				// A first key holds before itself too, so the target's space is keyed just before the range when no earlier key keeps it
				if (!bReplace && !KeyTimes.IsEmpty() && Keys[0] != ValueAtStart && (Data.GetTimes().IsEmpty() || Data.GetTimes()[0] >= Times.Start))
				{
					KeyTimes.Insert(Times.Start - 1, 0);
					Keys.Insert(ValueAtStart, 0);
				}
				if (bReplaceRange && !KeyTimes.IsEmpty())
				{
					// Removes the range's keys with the key-deleted listeners detached
					FMovieSceneChannelDataKeyDeletedEvent SavedKeyDeletedEvent = MoveTemp(Channel.OnKeyDeletedEvent());
					for (int32 Index = Data.GetTimes().Num() - 1; Index >= 0; --Index)
					{
						const FFrameNumber KeyTime = Data.GetTimes()[Index];
						if (KeyTime >= Times.Start && KeyTime < End)
						{
							Data.RemoveKey(Index);
						}
					}
					Channel.OnKeyDeletedEvent() = MoveTemp(SavedKeyDeletedEvent);
				}
				if (EndKey.IsSet() && !KeyTimes.IsEmpty())
				{
					KeyTimes.Add(End);
					Keys.Add(EndKey.GetValue());
				}
				for (int32 Index = 0; Index < KeyTimes.Num(); ++Index)
				{
					if (Data.FindKey(KeyTimes[Index]) != INDEX_NONE)
					{
						++NumDropped;
						continue;
					}
					Data.AddKey(KeyTimes[Index], Keys[Index]);
				}
				if (bReplace)
				{
					if (FileChannel.bHasDefaultValue)
					{
						Channel.SetDefault(ToKey(FileChannel.DefaultValue));
					}
					else
					{
						Channel.ClearDefault();
					}
				}
				return NumDropped;
			}

			/** Every key of a created section's channel is the file's; an existing section's channel is merged by Options.Merge. */
			template<typename ChannelType>
			int32 MergeKeys(const FUSDAnimChannel& FileChannel, ChannelType& Channel, bool bCreatedSection) const
			{
				if (bCreatedSection)
				{
					return ReplaceChannelKeys(FileChannel, Channel, Times);
				}
				return IsRangeMerge() ? ReplaceRangeKeys(FileChannel, Channel, Times) : InsertChannelKeys(FileChannel, Channel, Times);
			}

			/** MergeKeys for a curve; bOutWritten says whether Replace or Additive wrote the range of an existing section's channel. */
			template<typename ChannelType>
			int32 MergeCurveKeys(const FUSDAnimChannel& FileChannel, ChannelType& Channel, bool bCreatedSection, bool& bOutWritten) const
			{
				if (bCreatedSection || !IsRangeMerge())
				{
					return MergeKeys(FileChannel, Channel, bCreatedSection);
				}
				return ReplaceRangeKeys(FileChannel, Channel, Times, &bOutWritten);
			}

			/** MergeKeys for a bool, byte or integer channel; in a blending merge, an existing section's channel keeps its keys or takes the file's. */
			template<typename ChannelType>
			int32 MergeDiscreteKeys(const FUSDAnimChannel& FileChannel, ChannelType& Channel, bool bCreatedSection) const
			{
				if (bCreatedSection || !IsBlendingMerge())
				{
					return MergeKeys(FileChannel, Channel, bCreatedSection);
				}
				return BlendDiscreteRangeKeys(FileChannel, Channel, Times, BlendSettings);
			}

			/** Runs a key task; bOutWritten says whether a curve's range was written for a blending merge to blend. */
			void RunKeyTask(const FKeyTask& Task, int32& OutDropped, bool& bOutWritten) const
			{
				// Section-relative keys shift from the import frame measured from the section's origin before the import
				const FFrameNumber* OldOrigin = Task.RelativeSection ? PendingRangeOrigins.Find(Task.RelativeSection) : nullptr;
				const FFrameNumber ShiftFrom = OldOrigin ? Times.Start - *OldOrigin : Times.Start;
				switch (Task.Type)
				{
				case EKeyTaskType::Float:
					OutDropped = MergeCurveKeys(*Task.FileChannel, *static_cast<FMovieSceneFloatChannel*>(Task.Channel), Task.bReplace, bOutWritten);
					break;
				case EKeyTaskType::Double:
					OutDropped = MergeCurveKeys(*Task.FileChannel, *static_cast<FMovieSceneDoubleChannel*>(Task.Channel), Task.bReplace, bOutWritten);
					break;
				case EKeyTaskType::Bool:
					OutDropped = MergeDiscreteKeys(*Task.FileChannel, *static_cast<FMovieSceneBoolChannel*>(Task.Channel), Task.bReplace);
					break;
				case EKeyTaskType::Byte:
					OutDropped = MergeDiscreteKeys(*Task.FileChannel, *static_cast<FMovieSceneByteChannel*>(Task.Channel), Task.bReplace);
					break;
				case EKeyTaskType::Integer:
					OutDropped = MergeDiscreteKeys(*Task.FileChannel, *static_cast<FMovieSceneIntegerChannel*>(Task.Channel), Task.bReplace);
					break;
				case EKeyTaskType::Constraint:
					// A created constraint channel takes the file's keys through the bool overload
					OutDropped = MergeKeys(*Task.FileChannel, *static_cast<FMovieSceneConstraintChannel*>(Task.Channel), Task.bReplace);
					break;
				case EKeyTaskType::Space:
					OutDropped = ImportSpaceKeys(*Task.Space, *static_cast<FMovieSceneControlRigSpaceChannel*>(Task.Channel), Task.bReplace);
					break;
				case EKeyTaskType::ShiftFloat:
					ShiftChannelKeys(*static_cast<FMovieSceneFloatChannel*>(Task.Channel), ShiftFrom, Times.Length);
					break;
				case EKeyTaskType::ShiftDouble:
					ShiftChannelKeys(*static_cast<FMovieSceneDoubleChannel*>(Task.Channel), ShiftFrom, Times.Length);
					break;
				case EKeyTaskType::ShiftBool:
					ShiftChannelKeys(*static_cast<FMovieSceneBoolChannel*>(Task.Channel), ShiftFrom, Times.Length);
					break;
				case EKeyTaskType::ShiftByte:
					ShiftChannelKeys(*static_cast<FMovieSceneByteChannel*>(Task.Channel), ShiftFrom, Times.Length);
					break;
				case EKeyTaskType::ShiftInteger:
					ShiftChannelKeys(*static_cast<FMovieSceneIntegerChannel*>(Task.Channel), ShiftFrom, Times.Length);
					break;
				case EKeyTaskType::ShiftSpace:
					ShiftSpaceKeys(*static_cast<FMovieSceneControlRigSpaceChannel*>(Task.Channel));
					break;
				case EKeyTaskType::Shift:
					ShiftChannelKeys(*Task.Channel, ShiftFrom, Times.Length);
					break;
				}
				// Section-relative keys keep their sequence times when the section's origin moves
				if (OldOrigin)
				{
					const FFrameNumber OriginDelta = GetRelativeOrigin(*Task.RelativeSection) - *OldOrigin;
					if (OriginDelta.Value != 0)
					{
						Task.Channel->Offset(-OriginDelta);
					}
				}
			}

			/**
			 * Keys the end key the file's curves get into the existing channels that baked keys go into: with Insert, the value at the import frame
			 * before keys move; with Replace and Additive, the channel's own value at the range end, with the range emptied. A blending merge leaves
			 * the channels as they are when no baked sample imports.
			 */
			void AddBakedEndKeys()
			{
				if (IsBlendingMerge() && GetKeptSamples().IsEmpty())
				{
					return;
				}
				for (const FBakedControl& Baked : BakedControls)
				{
					const UControlRig* ControlRig = GetTrackTarget(Baked.Ref).ControlRig;
					if (!ControlRig || !Baked.Section || !PendingRanges.Contains(Baked.Section))
					{
						continue;
					}
					const TArrayView<FMovieSceneFloatChannel*> Channels = FControlRigSequencerHelpers::GetFloatChannels(ControlRig, Baked.Target->Name, Baked.Section);
					const uint32 RotationOffsets = GetRotationOffsets(Baked.Target->Type);
					for (int32 Index = 0; Index < Channels.Num(); ++Index)
					{
						PrepareBakedChannel(*Channels[Index], (RotationOffsets & (1u << Index)) != 0, Baked.Section);
					}
				}
				for (const FBakedComponent& Baked : BakedComponents)
				{
					if (!Baked.Section || !PendingRanges.Contains(Baked.Section))
					{
						continue;
					}
					const TArrayView<FMovieSceneDoubleChannel*> Channels = Baked.Section->GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>();
					const uint32 RotationOffsets = GetRotationOffsets(ERigControlType::Transform);
					for (int32 Index = 0; Index < Channels.Num(); ++Index)
					{
						PrepareBakedChannel(*Channels[Index], (RotationOffsets & (1u << Index)) != 0, Baked.Section);
					}
				}
			}

			/** Keys a channel's baked end key; in a blending merge, first notes it with its keys from before the import, under the section its baked keys go into. */
			template<typename ChannelType>
			void PrepareBakedChannel(ChannelType& Channel, bool bRotation, const UMovieSceneSection* Section)
			{
				if (IsBlendingMerge())
				{
					FBlendChannel& Blend = BlendChannels.AddDefaulted_GetRef();
					Blend.Channel = &Channel;
					Blend.bDouble = std::is_same_v<ChannelType, FMovieSceneDoubleChannel>;
					Blend.bRotation = bRotation;
					Blend.bBaked = true;
					CopyFromChannel(Channel, Blend.Current);
					BakedBlendIndices.FindOrAdd(Section).Add(BlendChannels.Num() - 1);
				}
				if (IsRangeMerge())
				{
					PrepareReplaceRange(Channel, Times);
				}
				else
				{
					AddInsertEndKey(Channel, Times);
				}
			}

			/** Marks the channels noted for a section's baked keys as written, once those keys are in. */
			void MarkBakedWritten(const UMovieSceneSection* Section)
			{
				if (const TArray<int32>* Indices = BakedBlendIndices.Find(Section))
				{
					for (const int32 Index : *Indices)
					{
						BlendChannels[Index].bWritten = true;
					}
				}
			}

			void CopyKeys()
			{
				BlendSettings.bAdditive = Options.Merge == EUSDAnimImportMerge::Additive;
				BlendSettings.Weight = Options.MergeWeight;
				if (const IConsoleVariable* LinearCubic = IConsoleManager::Get().FindConsoleVariable(TEXT("Sequencer.LinearCubicInterpolation")))
				{
					BlendSettings.bLinearCubicInterpolation = LinearCubic->GetInt() != 0;
				}
				for (const FSectionKeysPlan& Plan : SectionKeysPlans)
				{
					if (GetFileTrack(Plan.Ref).Kind == EUSDAnimTrackKind::ControlRig)
					{
						BuildRigSectionTasks(Plan);
					}
					else
					{
						BuildTransformSectionTasks(Plan);
					}
				}
				BuildSpaceTasks();
				BuildConstraintTasks();
				BuildShiftTasks();
				AddBakedEndKeys();

				TArray<int32> Dropped;
				Dropped.SetNumZeroed(KeyTasks.Num());
				TArray<bool> Written;
				Written.SetNumZeroed(KeyTasks.Num());
				ParallelFor(TEXT("SequencerAnimUSD.ImportKeys"), KeyTasks.Num(), 1, [this, &Dropped, &Written](int32 Index)
				{
					RunKeyTask(KeyTasks[Index], Dropped[Index], Written[Index]);
				}, Schema::IsParallelIOEnabled() ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread);

				int32 NumDropped = 0;
				for (int32 Index = 0; Index < KeyTasks.Num(); ++Index)
				{
					NumDropped += Dropped[Index];
					if (BlendChannels.IsValidIndex(KeyTasks[Index].BlendIndex))
					{
						BlendChannels[KeyTasks[Index].BlendIndex].bWritten = Written[Index];
					}
					if (KeyTasks[Index].FileChannel || KeyTasks[Index].Space)
					{
						++Result.NumChannels;
					}
				}
				if (NumDropped > 0)
				{
					Warn(FString::Printf(TEXT("%d keys land on a time that already has a key and are left out"), NumDropped));
				}

				// Play rate curves cache their integral
				for (const TPair<UMovieSceneSection*, TRange<FFrameNumber>>& Pair : PendingRanges)
				{
					if (UMovieScenePlayRateCurve* PlayRateCurve = GetPlayRateCurve(*Pair.Key))
					{
						PlayRateCurve->bUpToDate = false;
					}
				}
			}

			static UMovieSceneTimeWarpGetter* GetCustomTimeWarp(UMovieSceneSection& Section)
			{
				const FMovieSceneTimeWarpVariant* Variant = Section.GetTimeWarp();
				return Variant && Variant->GetType() == EMovieSceneTimeWarpType::Custom ? Variant->AsCustom() : nullptr;
			}

			static UMovieScenePlayRateCurve* GetPlayRateCurve(UMovieSceneSection& Section)
			{
				return Cast<UMovieScenePlayRateCurve>(GetCustomTimeWarp(Section));
			}

			/** The time that section-relative key times, such as a time warp's, count from: the section start, or 0 without one. */
			static FFrameNumber GetRelativeOrigin(const UMovieSceneSection& Section)
			{
				return Section.HasStartFrame() ? Section.GetInclusiveStartFrame() : FFrameNumber(0);
			}

			void CopyTimeWarpKeys()
			{
				for (const FTimeWarpPlan& Plan : TimeWarpPlans)
				{
					// A time warp keeps every key; the section's range limits it. Its key times and values count from its section's origin
					FImportTimes AllKeys = Times;
					AllKeys.bClipToRange = false;
					AllKeys.FileStart -= Plan.FileOrigin;
					AllKeys.FileEnd -= Plan.FileOrigin;
					AllKeys.Start -= GetRelativeOrigin(*Plan.Section);

					const FUSDAnimChannel& Curve = Plan.TimeWarp->Curve;
					if (UMovieScenePlayRateCurve* PlayRateCurve = Cast<UMovieScenePlayRateCurve>(Plan.Getter))
					{
						ReplaceChannelKeys(Curve, PlayRateCurve->PlayRate, AllKeys);
						PlayRateCurve->bUpToDate = false;
						++Result.NumChannels;
					}
					else if (UMovieSceneTimeWarpCurve* TimeWarpCurve = Cast<UMovieSceneTimeWarpCurve>(Plan.Getter))
					{
						// Values are times too, and their slopes don't change with the tick rate
						FUSDAnimChannel Mapped = Curve;
						const double TangentScale = Times.GetTangentScale();
						for (double& Value : Mapped.Values)
						{
							Value = AllKeys.ToTargetTicks(Value);
						}
						if (Mapped.bHasDefaultValue)
						{
							Mapped.DefaultValue = AllKeys.ToTargetTicks(Mapped.DefaultValue);
						}
						for (TArray<float>* Tangents : { &Mapped.ArriveTangents, &Mapped.LeaveTangents })
						{
							for (float& Tangent : *Tangents)
							{
								Tangent = static_cast<float>(Tangent / TangentScale);
							}
						}
						ReplaceChannelKeys(Mapped, TimeWarpCurve->Channel, AllKeys);
						++Result.NumChannels;
					}
				}
			}

			/** Marks every section the import wrote keys into as changed. */
			void MarkWrittenSectionsChanged()
			{
				TSet<UMovieSceneSection*> Written;
				for (const FSectionKeysPlan& Plan : SectionKeysPlans)
				{
					Written.Add(Plan.Section);
				}
				for (const TPair<UMovieSceneSection*, TRange<FFrameNumber>>& Pair : PendingRanges)
				{
					Written.Add(Pair.Key);
				}
				for (const FConstraintPlan& Plan : ConstraintPlans)
				{
					Written.Add(Plan.Section);
				}
				for (const TUniquePtr<FSpacePlan>& Plan : SpacePlans)
				{
					Written.Add(Plan->Section);
				}
				for (const FTimeWarpPlan& Plan : TimeWarpPlans)
				{
					Written.Add(Plan.Section);
				}
				for (UMovieSceneSection* Section : Written)
				{
					if (Section)
					{
						Section->MarkAsChanged();
					}
				}
			}

			// Baked fallback

			/** The baked samples that import, one per target tick: one every BakeInterval file display frames from the first in range, and the last. */
			TArray<int32> GetKeptSamples() const
			{
				TArray<int32> InRange;
				for (int32 Sample = 0; Sample < File.Header.BakeFrameCount; ++Sample)
				{
					const int32 FileTicks = File.Header.GetBakeTime(Sample).RoundToFrame().Value;
					if (Times.IsInRange(FileTicks) && Times.IsKeptByFit(Times.ToTarget(FileTicks)))
					{
						InRange.Add(Sample);
					}
				}
				TArray<int32> Samples;
				const int32 Step = FMath::Max(1, File.Header.BakeFrameStep);
				const int32 Interval = Options.BakedKeyReduction == EUSDAnimBakedKeyReduction::Bake ? FMath::Max(1, Options.BakeInterval) : 1;
				FFrameNumber PreviousFrame;
				for (int32 Index = 0; Index < InRange.Num(); ++Index)
				{
					const bool bLast = Index == InRange.Num() - 1;
					if (((InRange[Index] - InRange[0]) * Step) % Interval != 0 && !bLast)
					{
						continue;
					}
					const FFrameNumber Frame = Times.ToTarget(File.Header.GetBakeTime(InRange[Index]).RoundToFrame().Value);
					if (!Samples.IsEmpty() && Frame <= PreviousFrame)
					{
						// The last sample takes the tick it shares
						if (bLast)
						{
							Samples.Last() = InRange[Index];
						}
						continue;
					}
					Samples.Add(InRange[Index]);
					PreviousFrame = Frame;
				}
				return Samples;
			}

			TRange<FFrameNumber> GetBakedRange() const
			{
				const TArray<int32> Samples = GetKeptSamples();
				if (Samples.IsEmpty())
				{
					return TRange<FFrameNumber>::Empty();
				}
				const FFrameNumber First = Times.ToTarget(File.Header.GetBakeTime(Samples[0]).RoundToFrame().Value);
				const FFrameNumber Last = Times.ToTarget(File.Header.GetBakeTime(Samples.Last()).RoundToFrame().Value);
				return TRange<FFrameNumber>(TRangeBound<FFrameNumber>::Inclusive(First), TRangeBound<FFrameNumber>::Inclusive(Last));
			}

			void ApplyBakedFallbacks()
			{
				const TArray<int32> Samples = GetKeptSamples();
				TArray<FFrameNumber> Frames;
				for (const int32 Sample : Samples)
				{
					Frames.Add(Times.ToTarget(File.Header.GetBakeTime(Sample).RoundToFrame().Value));
				}
				if (Frames.IsEmpty())
				{
					return;
				}
				KeyBakedControls(Samples, Frames);
				for (const FBakedComponent& Baked : BakedComponents)
				{
					if (KeyBakedComponent(*Baked.Section, *Baked.Transforms, Samples, Frames, GetFileScaleSigns(Baked.FileSection, Samples), Baked.RelativeTargetValues))
					{
						MarkBakedWritten(Baked.Section);
					}
					++Result.NumBakedControls;
				}
				if (Options.BakedKeyReduction == EUSDAnimBakedKeyReduction::SmartReduce && Sequencer.IsValid())
				{
					SmartReduceBakedKeys();
				}
			}

			void KeyBakedControls(const TArray<int32>& Samples, const TArray<FFrameNumber>& Frames)
			{
				// Grouped per section so each group is keyed with one evaluation per frame
				TMap<UMovieSceneControlRigParameterSection*, TArray<const FBakedControl*>> Groups;
				for (const FBakedControl& Baked : BakedControls)
				{
					Groups.FindOrAdd(Baked.Section).Add(&Baked);
				}
				for (TPair<UMovieSceneControlRigParameterSection*, TArray<const FBakedControl*>>& Group : Groups)
				{
					const FTrackTarget& TrackTarget = GetTrackTarget(Group.Value[0]->Ref);
					UControlRig* ControlRig = TrackTarget.ControlRig;
					const URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
					const FUSDAnimBakedRig* BakedRig = GetFileComponent(Group.Value[0]->Ref).BakedRigs.FindByPredicate([&Group](const FUSDAnimBakedRig& Candidate)
					{
						return Candidate.TrackIndex == Group.Value[0]->Ref.Track;
					});
					if (!Hierarchy || !BakedRig)
					{
						continue;
					}
					// Parents first, so a child's rig-space value is relative to its parent's new pose
					Group.Value.Sort([Hierarchy](const FBakedControl& A, const FBakedControl& B)
					{
						return GetHierarchyDepth(*Hierarchy, FRigElementKey(A.Target->Name, ERigElementType::Control)) < GetHierarchyDepth(*Hierarchy, FRigElementKey(B.Target->Name, ERigElementType::Control));
					});

					TArray<FArrayOfRigControlTransforms> Controls;
					for (const FBakedControl* Baked : Group.Value)
					{
						const TArray<FTransform>& WorldTransforms = Baked->Target->Baked->WorldTransforms;
						FArrayOfRigControlTransforms& Control = Controls.AddDefaulted_GetRef();
						Control.ControlName = Baked->Target->Name;
						// The scale signs of the control's global offset transform
						const FVector FrameSigns = Hierarchy->GetGlobalControlOffsetTransform(FRigElementKey(Baked->Target->Name, ERigElementType::Control), true).GetScale3D();
						for (const int32 Sample : Samples)
						{
							const FTransform& WorldTransform = WorldTransforms[FMath::Clamp(Sample, 0, WorldTransforms.Num() - 1)];
							FTransform RigSpace = WorldTransform.GetRelativeTransform(BakedRig->GetComponentTransform(Sample));
							// The relative anchor's move, except where a constraint holds the control
							if (TrackTarget.AnchorMove.IsSet() && !IsHeldAfterImport(*Baked->Target, File.Header.GetBakeTime(Sample).RoundToFrame().Value))
							{
								RigSpace = RigSpace * TrackTarget.AnchorMove.GetValue();
							}
							Control.Transforms.Add(SplitWithScaleSigns(RigSpace.ToMatrixWithScale(), FrameSigns));
						}
					}
					if (UControlRigSequencerEditorLibrary::BatchSetControlTransforms(Request.Sequence, ControlRig, Controls, Frames, EControlRigTransformSpace::Global, Group.Key, EMovieSceneTimeUnit::TickResolution))
					{
						MarkBakedWritten(Group.Key);
					}
					Result.NumBakedControls += Controls.Num();
				}
			}

			/** The signs of a file Transform section's scale channels at each sample; +1 without the section or for a channel it doesn't have. */
			TArray<FVector> GetFileScaleSigns(const FUSDAnimSection* FileSection, const TArray<int32>& Samples) const
			{
				TArray<FVector> Signs;
				Signs.Init(FVector::OneVector, Samples.Num());
				if (!FileSection)
				{
					return Signs;
				}
				const TCHAR* const ScaleNames[] = { TEXT("Scale.X"), TEXT("Scale.Y"), TEXT("Scale.Z") };
				for (int32 Axis = 0; Axis < 3; ++Axis)
				{
					const FUSDAnimChannel* Channel = FileSection->Channels.FindByPredicate([Name = ScaleNames[Axis]](const FUSDAnimChannel& Candidate)
					{
						return ChannelSuffix(Candidate.Name, FString()).Equals(Name, ESearchCase::IgnoreCase);
					});
					if (!Channel && FileSection->Channels.Num() == 9)
					{
						Channel = &FileSection->Channels[6 + Axis];
					}
					FMovieSceneDoubleChannel Curve;
					if (!Channel || !MakeFileCurve(*Channel, File.Header.TickResolution, Curve))
					{
						continue;
					}
					for (int32 Index = 0; Index < Samples.Num(); ++Index)
					{
						double Value = 1.0;
						if (Curve.Evaluate(FFrameTime(File.Header.GetBakeTime(Samples[Index]).RoundToFrame().Value), Value) && Value < 0.0)
						{
							Signs[Index][Axis] = -1.0;
						}
					}
				}
				return Signs;
			}

			/**
			 * Keys a Transform section from baked transforms, split with ScaleSigns (one per sample); with RelativeTargetValues, each channel
			 * moves so the first sample lands on them. False when nothing was keyed.
			 */
			static bool KeyBakedComponent(UMovieScene3DTransformSection& Section, const TArray<FTransform>& Transforms, const TArray<int32>& Samples, const TArray<FFrameNumber>& Frames,
				const TArray<FVector>& ScaleSigns, const TArray<double>& RelativeTargetValues)
			{
				const TArrayView<FMovieSceneDoubleChannel*> Channels = Section.GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>();
				if (Channels.Num() < 9 || Transforms.IsEmpty() || Samples.IsEmpty() || ScaleSigns.Num() != Samples.Num())
				{
					return false;
				}
				const auto GetSampleTransform = [&Transforms, &Samples, &ScaleSigns](int32 Index)
				{
					return SplitWithScaleSigns(Transforms[FMath::Clamp(Samples[Index], 0, Transforms.Num() - 1)].ToMatrixWithScale(), ScaleSigns[Index]);
				};
				TArray<double> Offsets;
				Offsets.SetNumZeroed(9);
				if (RelativeTargetValues.Num() == 9)
				{
					const FTransform First = GetSampleTransform(0);
					const TArray<double> FirstValues = ToTransformChannelValues(First.GetTranslation(), First.GetRotation().Rotator(), First.GetScale3D());
					for (int32 ChannelIndex = 0; ChannelIndex < 9; ++ChannelIndex)
					{
						Offsets[ChannelIndex] = RelativeTargetValues[ChannelIndex] - FirstValues[ChannelIndex];
					}
				}
				Section.Modify();
				FRotator PreviousRotation = FRotator::ZeroRotator;
				for (int32 Index = 0; Index < Samples.Num(); ++Index)
				{
					const FTransform Transform = GetSampleTransform(Index);
					FRotator Rotation = Transform.GetRotation().Rotator();
					if (Index > 0)
					{
						FMath::WindRelativeAnglesDegrees(PreviousRotation.Roll, Rotation.Roll);
						FMath::WindRelativeAnglesDegrees(PreviousRotation.Pitch, Rotation.Pitch);
						FMath::WindRelativeAnglesDegrees(PreviousRotation.Yaw, Rotation.Yaw);
					}
					PreviousRotation = Rotation;
					const TArray<double> Values = ToTransformChannelValues(Transform.GetTranslation(), Rotation, Transform.GetScale3D());
					for (int32 ChannelIndex = 0; ChannelIndex < 9; ++ChannelIndex)
					{
						Channels[ChannelIndex]->AddCubicKey(Frames[Index], Values[ChannelIndex] + Offsets[ChannelIndex], RCTM_SmartAuto);
					}
				}
				for (int32 ChannelIndex = 0; ChannelIndex < 9; ++ChannelIndex)
				{
					Channels[ChannelIndex]->AutoSetTangents();
				}
				return true;
			}

			void SmartReduceBakedKeys()
			{
				const TSharedRef<ISequencer> SequencerRef = Sequencer.ToSharedRef();
				const TRange<FFrameNumber> Range = GetBakedRange();
				const FName FloatType = FMovieSceneFloatChannel::StaticStruct()->GetFName();
				const auto ReduceControl = [this, &SequencerRef, &Range, FloatType](UMovieSceneControlRigParameterSection& Section, const UControlRig& ControlRig, FName ControlName)
				{
					const TPair<const FChannelMapInfo*, int32> Info = FControlRigSequencerHelpers::GetInfoAndNumFloatChannels(&ControlRig, ControlName, &Section);
					if (!Info.Key)
					{
						return;
					}
					TArray<int32> Indices;
					for (int32 Offset = 0; Offset < Info.Value; ++Offset)
					{
						Indices.Add(Info.Key->ChannelIndex + Offset);
					}
					SmartReduceChannels(SequencerRef, Options.SmartReduce, Section, FloatType, Indices, Range);
				};
				for (const FBakedControl& Baked : BakedControls)
				{
					if (const UControlRig* ControlRig = GetTrackTarget(Baked.Ref).ControlRig)
					{
						ReduceControl(*Baked.Section, *ControlRig, Baked.Target->Name);
					}
				}
				for (const TPair<UMovieSceneControlRigParameterSection*, TPair<const UControlRig*, FName>>& Baked : BakedValueSections)
				{
					ReduceControl(*Baked.Key, *Baked.Value.Key, Baked.Value.Value);
				}
				const FName DoubleType = FMovieSceneDoubleChannel::StaticStruct()->GetFName();
				for (const FBakedComponent& Baked : BakedComponents)
				{
					SmartReduceChannels(SequencerRef, Options.SmartReduce, *Baked.Section, DoubleType, { 0, 1, 2, 3, 4, 5, 6, 7, 8 }, Range);
				}
			}

			/** Blends every written channel of BlendChannels, then marks the written sections changed again. */
			void BlendWrittenChannels()
			{
				if (BlendChannels.IsEmpty())
				{
					return;
				}
				ParallelFor(TEXT("SequencerAnimUSD.BlendKeys"), BlendChannels.Num(), 1, [this](int32 Index)
				{
					const FBlendChannel& Blend = BlendChannels[Index];
					if (!Blend.bWritten)
					{
						// A channel whose baked keys weren't made goes back to its keys from before the import
						if (Blend.bBaked && Blend.bDouble)
						{
							CopyToChannel(Blend.Current, *static_cast<FMovieSceneDoubleChannel*>(Blend.Channel));
						}
						else if (Blend.bBaked)
						{
							CopyToChannel(Blend.Current, *static_cast<FMovieSceneFloatChannel*>(Blend.Channel));
						}
						return;
					}
					FBlendSettings Settings = BlendSettings;
					Settings.bRotation = Blend.bRotation;
					if (Blend.bDouble)
					{
						BlendRangeKeys(Blend.Current, *static_cast<FMovieSceneDoubleChannel*>(Blend.Channel), Times, Settings);
					}
					else
					{
						BlendRangeKeys(Blend.Current, *static_cast<FMovieSceneFloatChannel*>(Blend.Channel), Times, Settings);
					}
				}, Schema::IsParallelIOEnabled() ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread);
				MarkWrittenSectionsChanged();
			}

			void Finish()
			{
				FinishAnimLayers();
				for (UMovieSceneSection* Section : SectionsToLock)
				{
					Section->SetIsLocked(true);
				}
				if (Sequencer.IsValid())
				{
					Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::MovieSceneStructureItemsChanged);
				}
				MovieScene->MarkPackageDirty();
			}

			const FImportRequest& Request;
			const FUSDAnimImportOptions& Options;
			const FUSDAnimFile& File;
			FUSDAnimResult& Result;
			FUSDAnimMessages& Messages;
			const bool bPreview;

			UMovieScene* MovieScene = nullptr;
			TUniquePtr<FSequenceEvaluator> Evaluator;
			TSharedPtr<ISequencer> Sequencer;
			bool bLibrarySequencer = false;
			UWorld* World = nullptr;
			FImportTimes Times;

			TArray<FCharacterTarget> Targets;
			TSet<UMovieSceneTrack*> UsedTracks;
			TSet<UMovieSceneSection*> CreatedSections;

			/** One per file layer; only layers above Base are used. */
			TArray<FLayerTarget> LayerTargets;
			bool bImportLayers = false;
			bool bLayersChanged = false;
			int32 KeyedLayerBefore = INDEX_NONE;
			TMap<UMovieSceneTrack*, FSectionsToKey> SectionsToKeyBefore;

			/** The sections of the anim layers the import uses, which row matching leaves to their layers. */
			TSet<UMovieSceneSection*> LayerSections;
			TSet<UMovieSceneSection*> AssignedLayerSections;
			TMap<UMovieSceneSection*, TRange<FFrameNumber>> PendingRanges;

			/** The origin of section-relative keys of each PendingRanges section, before its range changes. */
			TMap<const UMovieSceneSection*, FFrameNumber> PendingRangeOrigins;
			TSet<UMovieSceneControlRigParameterSection*> SectionsToReconstruct;
			TArray<UMovieSceneSection*> SectionsToLock;

			TArray<FSectionKeysPlan> SectionKeysPlans;
			TArray<TUniquePtr<FSpacePlan>> SpacePlans;
			TArray<FFileRef> ConstraintQueue;
			TArray<FAttachTarget> AttachQueue;
			TArray<FConstraintPlan> ConstraintPlans;
			TArray<FTimeWarpPlan> TimeWarpPlans;

			TArray<FKeyTask> KeyTasks;
			TSet<FMovieSceneChannel*> CoveredChannels;
			TArray<TUniquePtr<FUSDAnimChannel>> SyntheticChannels;
			TArray<FBakedControl> BakedControls;
			TArray<TPair<UMovieSceneControlRigParameterSection*, TPair<const UControlRig*, FName>>> BakedValueSections;
			TArray<FBakedComponent> BakedComponents;

			/** The curves a blending merge blends after the baked fallback, and how. */
			TArray<FBlendChannel> BlendChannels;
			FBlendSettings BlendSettings;

			/** The blend channels noted for each section's baked keys. */
			TMap<const UMovieSceneSection*, TArray<int32>> BakedBlendIndices;

			/** Existing Transform sections' masks from before the file's were added. */
			TMap<UMovieScene3DTransformSection*, FMovieSceneTransformMask> TransformMasksBefore;

			/** The Transform channels that Import Relative moved, which key tasks point into. */
			TArray<TUniquePtr<TArray<FUSDAnimChannel>>> RelativeChannelSets;
		};
	}

	TArray<FPairing> PairCharacters(const TArray<FPairingIdentity>& Characters, const TArray<FPairingIdentity>& Candidates, bool bPairRemaining, TArray<FString>& OutWarnings)
	{
		using ImporterPrivate::SharesAny;

		TArray<FPairing> Pairings;
		Pairings.SetNum(Characters.Num());
		TArray<bool> CandidateUsed;
		CandidateUsed.Init(false, Candidates.Num());

		struct FRule
		{
			const TCHAR* Name;
			TFunction<bool(const FPairingIdentity&, const FPairingIdentity&)> Matches;

			/** Compares contents, so it only runs with bPairRemaining. */
			bool bByContents = false;
		};
		const FRule Rules[] = {
			{ TEXT("binding GUID and actor label"), [](const FPairingIdentity& Character, const FPairingIdentity& Candidate)
				{
					return Character.BindingGuid.IsValid() && Character.BindingGuid == Candidate.BindingGuid && !Character.ActorLabel.IsEmpty() && Character.ActorLabel == Candidate.ActorLabel;
				} },
			{ TEXT("actor label"), [](const FPairingIdentity& Character, const FPairingIdentity& Candidate)
				{
					return !Character.ActorLabel.IsEmpty() && Character.ActorLabel == Candidate.ActorLabel;
				} },
			{ TEXT("binding name"), [](const FPairingIdentity& Character, const FPairingIdentity& Candidate)
				{
					return !Character.BindingName.IsEmpty() && Character.BindingName == Candidate.BindingName;
				} },
			{ TEXT("binding GUID (the actor label differs)"), [](const FPairingIdentity& Character, const FPairingIdentity& Candidate)
				{
					return Character.BindingGuid.IsValid() && Character.BindingGuid == Candidate.BindingGuid;
				} },
			{ TEXT("Control Rig"), [](const FPairingIdentity& Character, const FPairingIdentity& Candidate)
				{
					return SharesAny(Character.RigAssets, Candidate.RigAssets) || SharesAny(Character.RigVariantGuids, Candidate.RigVariantGuids);
				}, true },
			{ TEXT("skeletal mesh"), [](const FPairingIdentity& Character, const FPairingIdentity& Candidate)
				{
					return SharesAny(Character.SkeletalMeshPaths, Candidate.SkeletalMeshPaths);
				}, true },
			{ TEXT("skeleton"), [](const FPairingIdentity& Character, const FPairingIdentity& Candidate)
				{
					return SharesAny(Character.SkeletonPaths, Candidate.SkeletonPaths);
				}, true },
			{ TEXT("actor class"), [](const FPairingIdentity& Character, const FPairingIdentity& Candidate)
				{
					return !Character.ActorClassPath.IsEmpty() && Character.ActorClassPath == Candidate.ActorClassPath;
				}, true },
		};

		for (const FRule& Rule : Rules)
		{
			if (Rule.bByContents && !bPairRemaining)
			{
				continue;
			}
			TArray<TArray<int32>> Claims;
			Claims.SetNum(Characters.Num());
			TArray<int32> ClaimCounts;
			ClaimCounts.SetNumZeroed(Candidates.Num());
			for (int32 CharacterIndex = 0; CharacterIndex < Characters.Num(); ++CharacterIndex)
			{
				if (Pairings[CharacterIndex].CandidateIndex != INDEX_NONE)
				{
					continue;
				}
				for (int32 CandidateIndex = 0; CandidateIndex < Candidates.Num(); ++CandidateIndex)
				{
					if (!CandidateUsed[CandidateIndex] && Rule.Matches(Characters[CharacterIndex], Candidates[CandidateIndex]))
					{
						Claims[CharacterIndex].Add(CandidateIndex);
						++ClaimCounts[CandidateIndex];
					}
				}
			}
			for (int32 CharacterIndex = 0; CharacterIndex < Characters.Num(); ++CharacterIndex)
			{
				const TArray<int32>& Claim = Claims[CharacterIndex];
				if (Claim.Num() == 1 && ClaimCounts[Claim[0]] == 1)
				{
					Pairings[CharacterIndex].CandidateIndex = Claim[0];
					Pairings[CharacterIndex].MatchedBy = Rule.Name;
					CandidateUsed[Claim[0]] = true;
				}
				else if (!Claim.IsEmpty())
				{
					OutWarnings.Add(FString::Printf(TEXT("File character '%s' matches more than one binding by %s; that rule is skipped for it"), *Characters[CharacterIndex].BindingName, Rule.Name));
				}
			}
		}

		if (bPairRemaining)
		{
			int32 UnpairedCharacter = INDEX_NONE;
			int32 NumUnpaired = 0;
			for (int32 CharacterIndex = 0; CharacterIndex < Characters.Num(); ++CharacterIndex)
			{
				if (Pairings[CharacterIndex].CandidateIndex == INDEX_NONE)
				{
					UnpairedCharacter = CharacterIndex;
					++NumUnpaired;
				}
			}
			int32 UnusedCandidate = INDEX_NONE;
			int32 NumUnused = 0;
			for (int32 CandidateIndex = 0; CandidateIndex < Candidates.Num(); ++CandidateIndex)
			{
				if (!CandidateUsed[CandidateIndex])
				{
					UnusedCandidate = CandidateIndex;
					++NumUnused;
				}
			}
			if (NumUnpaired == 1 && NumUnused == 1)
			{
				Pairings[UnpairedCharacter].CandidateIndex = UnusedCandidate;
				Pairings[UnpairedCharacter].MatchedBy = TEXT("the only selected binding left");
			}
		}

		for (FPairing& Pairing : Pairings)
		{
			if (Pairing.CandidateIndex == INDEX_NONE)
			{
				Pairing.MatchedBy = bPairRemaining ? TEXT("no selected binding matches it by GUID, label, name, Control Rig, mesh, skeleton or class")
					: TEXT("no binding matches its binding GUID, actor label or binding name");
			}
		}
		return Pairings;
	}

	FUSDAnimResult ImportFile(const FImportRequest& Request, const FUSDAnimFile& File)
	{
		FUSDAnimResult Result;
		ImporterPrivate::FImporter Importer(Request, File, Result);
		Result.bSuccess = Importer.Run();
		return Result;
	}

	FUSDAnimResult ImportFile(const FImportRequest& Request, const FUSDAnimFile& File, const FString& FilePath, const FUSDAnimMessages& ReadMessages)
	{
		FUSDAnimResult Result = ImportFile(Request, File);
		Result.FilePath = FilePath;
		Result.Messages.Warnings.Insert(ReadMessages.Warnings, 0);
		Result.Messages.Infos.Insert(ReadMessages.Infos, 0);
		return Result;
	}

	FUSDAnimResult ImportFromFile(const FImportRequest& Request, const FString& FilePath)
	{
		// USD SDK errors go to the Message Log, as in Epic's USD importers
		FScopedUsdMessageLog UsdMessageLog;
		FUSDAnimFile File;
		FUSDAnimMessages ReadMessages;
		if (!ReadFile(FilePath, File, ReadMessages))
		{
			FUSDAnimResult Result;
			Result.FilePath = FilePath;
			Result.Messages = MoveTemp(ReadMessages);
			return Result;
		}
		return ImportFile(Request, File, FilePath, ReadMessages);
	}
}

#undef LOCTEXT_NAMESPACE
