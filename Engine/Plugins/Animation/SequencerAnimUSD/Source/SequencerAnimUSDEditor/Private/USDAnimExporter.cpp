// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimExporter.h"

#include "Animation/Skeleton.h"
#include "Async/ParallelFor.h"
#include "Channels/MovieSceneBoolChannel.h"
#include "Channels/MovieSceneByteChannel.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Channels/MovieSceneIntegerChannel.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "ConstraintChannel.h"
#include "Constraints/ControlRigTransformableHandle.h"
#include "ConstraintsManager.h"
#include "ControlRig.h"
#include "ControlRigAssetReference.h"
#include "ControlRigSequencerEditorLibrary.h"
#include "Engine/AssetUserData.h"
#include "Engine/EngineTypes.h"
#include "Engine/SkeletalMesh.h"
#include "GameFramework/Actor.h"
#include "Generators/MovieSceneEasingCurves.h"
#include "HAL/PlatformProcess.h"
#include "IControlRigObjectBinding.h"
#include "Interfaces/IPluginManager.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Misc/EngineVersion.h"
#include "Misc/ScopedSlowTask.h"
#include "MovieScene.h"
#include "MovieSceneNameableTrack.h"
#include "RigVMCore/RigVMVariant.h"
#include "Rigs/RigHierarchy.h"
#include "Sections/MovieScene3DAttachSection.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Sections/MovieSceneConstrainedSection.h"
#include "Sequencer/ControlRigSequencerHelpers.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Sequencer/MovieSceneControlRigSpaceChannel.h"
#include "SequencerAnimUSDLog.h"
#include "SkeletalMeshEngineData.h"
#include "Tracks/MovieScene3DAttachTrack.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieSceneTimeWarpTrack.h"
#include "Transform/TransformConstraint.h"
#include "Transform/TransformableHandle.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"
#include "USDAnimChannelUtils.h"
#include "USDAnimEvaluator.h"
#include "USDAnimPublicBaker.h"
#include "USDAnimRigUtils.h"
#include "USDAnimSchema.h"
#include "USDAnimWriter.h"
#include "USDErrorUtils.h"
#include "Variants/MovieScenePlayRateCurve.h"
#include "Variants/MovieSceneTimeWarpCurve.h"
#include "Variants/MovieSceneTimeWarpGetter.h"
#include "Variants/MovieSceneTimeWarpVariant.h"

#define LOCTEXT_NAMESPACE "SequencerAnimUSDExporter"

namespace UE::SequencerAnimUSD
{
	namespace ExporterPrivate
	{
		bool IsExportableTrack(const UMovieSceneTrack* Track)
		{
			return Track && (Track->IsA<UMovieSceneControlRigParameterTrack>() || Track->IsA<UMovieScene3DTransformTrack>() || Track->IsA<UMovieScene3DAttachTrack>());
		}

		TArray<UMovieSceneTrack*> GetExportableTracks(const UMovieScene& MovieScene, const FGuid& BindingGuid)
		{
			TArray<UMovieSceneTrack*> Tracks;
			if (const FMovieSceneBinding* Binding = MovieScene.FindBinding(BindingGuid))
			{
				for (UMovieSceneTrack* Track : Binding->GetTracks())
				{
					if (IsExportableTrack(Track))
					{
						Tracks.Add(Track);
					}
				}
			}
			return Tracks;
		}

		USceneComponent* GetRigBoundComponent(const UControlRig* ControlRig)
		{
			if (ControlRig)
			{
				if (const TSharedPtr<IControlRigObjectBinding> Binding = ControlRig->GetObjectBinding())
				{
					return Cast<USceneComponent>(Binding->GetBoundObject());
				}
			}
			return nullptr;
		}

		FString GetRigAsset(const UControlRig& ControlRig)
		{
			return ControlRig.GetAssetReference().ToSoftObjectPath().ToString();
		}

		FString GetActorLabel(const UObject* Object)
		{
			const AActor* Actor = Cast<AActor>(Object);
			if (!Actor)
			{
				if (const UActorComponent* Component = Cast<UActorComponent>(Object))
				{
					Actor = Component->GetOwner();
				}
			}
			return Actor ? Actor->GetActorLabel() : FString();
		}

		EUSDAnimBindingSpace GetBindingSpace(const FMovieSceneObjectBindingID& BindingID)
		{
			if (BindingID.IsFixedBinding())
			{
				return EUSDAnimBindingSpace::Fixed;
			}
			const FMovieSceneObjectBindingID LocalID = UE::MovieScene::FRelativeObjectBindingID(BindingID.GetGuid());
			return BindingID == LocalID ? EUSDAnimBindingSpace::Local : EUSDAnimBindingSpace::External;
		}

		FUSDAnimAxisFilter ToAxisFilter(const FFilterOptionPerAxis& Filter)
		{
			FUSDAnimAxisFilter Result;
			Result.bX = Filter.bX;
			Result.bY = Filter.bY;
			Result.bZ = Filter.bZ;
			return Result;
		}

		EUSDAnimConstraintType ToConstraintType(ETransformConstraintType Type)
		{
			switch (Type)
			{
			case ETransformConstraintType::Translation:
				return EUSDAnimConstraintType::Translation;
			case ETransformConstraintType::Rotation:
				return EUSDAnimConstraintType::Rotation;
			case ETransformConstraintType::Scale:
				return EUSDAnimConstraintType::Scale;
			case ETransformConstraintType::LookAt:
				return EUSDAnimConstraintType::LookAt;
			default:
				return EUSDAnimConstraintType::Parent;
			}
		}

		EUSDAnimAttachRule ToAttachRule(EAttachmentRule Rule)
		{
			switch (Rule)
			{
			case EAttachmentRule::KeepWorld:
				return EUSDAnimAttachRule::KeepWorld;
			case EAttachmentRule::SnapToTarget:
				return EUSDAnimAttachRule::SnapToTarget;
			default:
				return EUSDAnimAttachRule::KeepRelative;
			}
		}

		EUSDAnimDetachRule ToDetachRule(EDetachmentRule Rule)
		{
			return Rule == EDetachmentRule::KeepWorld ? EUSDAnimDetachRule::KeepWorld : EUSDAnimDetachRule::KeepRelative;
		}

		EUSDAnimPlayRateAnchorMode ToAnchorMode(EMovieScenePlayRateCurveAnchorMode Mode)
		{
			switch (Mode)
			{
			case EMovieScenePlayRateCurveAnchorMode::SequencePlaybackStart:
				return EUSDAnimPlayRateAnchorMode::SequencePlaybackStart;
			case EMovieScenePlayRateCurveAnchorMode::Manual:
				return EUSDAnimPlayRateAnchorMode::Manual;
			default:
				return EUSDAnimPlayRateAnchorMode::SectionRelative;
			}
		}

		EUSDAnimLayerType ToLayerType(EControlRigAnimLayerType Type)
		{
			switch (Type)
			{
			case EControlRigAnimLayerType::Base:
				return EUSDAnimLayerType::Base;
			case EControlRigAnimLayerType::Override:
				return EUSDAnimLayerType::Override;
			default:
				return EUSDAnimLayerType::Additive;
			}
		}

		/** Whether the sequence holds anim layer data. */
		bool HasAnimLayerData(const ULevelSequence& Sequence)
		{
			const FName AnimLayersClassName("AnimLayers");
			const TArray<UAssetUserData*>* UserData = Sequence.GetAssetUserDataArray();
			return UserData && UserData->ContainsByPredicate([&AnimLayersClassName](const UAssetUserData* Data)
			{
				return Data && Data->GetClass()->GetFName() == AnimLayersClassName;
			});
		}

		const TCHAR* TimeWarpTypeName(EMovieSceneTimeWarpType Type)
		{
			switch (Type)
			{
			case EMovieSceneTimeWarpType::FixedPlayRate:
				return TEXT("FixedPlayRate");
			case EMovieSceneTimeWarpType::Custom:
				return TEXT("Custom");
			case EMovieSceneTimeWarpType::FixedTime:
				return TEXT("FixedTime");
			case EMovieSceneTimeWarpType::FrameRate:
				return TEXT("FrameRate");
			case EMovieSceneTimeWarpType::Loop:
				return TEXT("Loop");
			case EMovieSceneTimeWarpType::Clamp:
				return TEXT("Clamp");
			case EMovieSceneTimeWarpType::LoopFloat:
				return TEXT("LoopFloat");
			case EMovieSceneTimeWarpType::ClampFloat:
				return TEXT("ClampFloat");
			default:
				return TEXT("Unknown");
			}
		}

		/** A built-in easing type name, the class path of a custom easing function, or empty without one. */
		FString EasingFunctionName(const TScriptInterface<IMovieSceneEasingFunction>& Easing)
		{
			const UObject* Object = Easing.GetObject();
			if (const UMovieSceneBuiltInEasingFunction* BuiltIn = Cast<UMovieSceneBuiltInEasingFunction>(Object))
			{
				return StaticEnum<EMovieSceneBuiltInEasing>()->GetNameStringByValue(static_cast<int64>(BuiltIn->Type));
			}
			return Object ? Object->GetClass()->GetPathName() : FString();
		}

		FUSDAnimSpace ToSpace(const FMovieSceneControlRigSpaceBaseKey& Key)
		{
			FUSDAnimSpace Space;
			switch (Key.SpaceType)
			{
			case EMovieSceneControlRigSpaceType::World:
				Space.Type = EUSDAnimSpaceType::World;
				break;
			case EMovieSceneControlRigSpaceType::ControlRig:
				Space.Type = EUSDAnimSpaceType::ControlRig;
				Space.ElementType = StaticEnum<ERigElementType>()->GetNameStringByValue(static_cast<int64>(Key.ControlRigElement.Type));
				Space.ElementName = Key.ControlRigElement.Name.ToString();
				break;
			default:
				Space.Type = EUSDAnimSpaceType::Parent;
				break;
			}
			return Space;
		}

		void CopySpaceChannel(const FMovieSceneControlRigSpaceChannel& Channel, FUSDAnimSpaceChannel& OutChannel)
		{
			const TMovieSceneChannelData<const FMovieSceneControlRigSpaceBaseKey> Data = Channel.GetData();
			const TArrayView<const FFrameNumber> Times = Data.GetTimes();
			const TArrayView<const FMovieSceneControlRigSpaceBaseKey> Values = Data.GetValues();
			OutChannel.Times.Reset(Times.Num());
			OutChannel.Values.Reset(Values.Num());
			for (int32 Index = 0; Index < Times.Num() && Index < Values.Num(); ++Index)
			{
				OutChannel.Times.Add(Times[Index].Value);
				OutChannel.Values.Add(ToSpace(Values[Index]));
			}
			const TOptional<FMovieSceneControlRigSpaceBaseKey> Default = Channel.GetDefault();
			OutChannel.bHasDefaultValue = Default.IsSet();
			OutChannel.DefaultValue = Default.IsSet() ? ToSpace(Default.GetValue()) : FUSDAnimSpace();
		}

		struct FCopyTask
		{
			const FMovieSceneChannel* Source = nullptr;
			EUSDAnimChannelType Type = EUSDAnimChannelType::Float;
			FUSDAnimChannel* Target = nullptr;
		};

		/** The objects of one exported character. */
		struct FCharacterSource
		{
			TWeakObjectPtr<AActor> Actor;

			/** The bound object of each exported component. */
			TArray<TWeakObjectPtr<UObject>> ComponentObjects;
		};

		/** An exported Control Rig track, with the reasons each control needs its baked data. */
		struct FRigRecord
		{
			int32 CharacterIndex = INDEX_NONE;
			int32 ComponentIndex = INDEX_NONE;
			int32 TrackIndex = INDEX_NONE;
			UControlRig* ControlRig = nullptr;
			TMap<FName, int32> Reasons;
		};

		/** A baked rig: the controls read after each evaluation. */
		struct FRigBake
		{
			TWeakObjectPtr<UControlRig> ControlRig;
			TWeakObjectPtr<USceneComponent> BoundComponent;
			FUSDAnimBakedRig* Out = nullptr;
			TArray<int32> ElementIndices;
		};

		/** A Control Rig track anywhere in the sequence, for the control targets of constraints. */
		struct FRigTrackInfo
		{
			FGuid BindingGuid;
			FString Asset;

			/** Position among the binding's Control Rig tracks with the same asset. */
			int32 TrackIndex = 0;
		};

		class FExporter
		{
		public:
			FExporter(const FExportRequest& InRequest, FUSDAnimFile& InFile, FUSDAnimMessages& InMessages)
				: Request(InRequest)
				, Options(InRequest.Options)
				, File(InFile)
				, Messages(InMessages)
			{
			}

			bool Run(const FString& FilePath)
			{
				if (!Gather())
				{
					return false;
				}

				const UE::FUsdStage Stage = CreateExportStage();
				FWriteOptions WriteOptions;
				WriteOptions.bWriteBakedSamples = false;
				WriteToStage(File, Stage, Messages, WriteOptions, &Layout);
				if (Layout.Characters.Num() != File.Characters.Num())
				{
					return false;
				}

				FPublicBaker PublicBaker(Stage, File.Header);
				AddPublicSources(Stage, PublicBaker);
				if (!Bake(PublicBaker))
				{
					return false;
				}
				WriteBakedSamples(File, Stage, Layout, Messages);
				PublicBaker.Author(Messages);
				return SaveStage(Stage, FilePath, Messages) && !Messages.HasErrors();
			}

			/** Prim names of the written characters, in file order. */
			TArray<FString> GetCharacterNames() const
			{
				TArray<FString> Names;
				for (const FStageLayout::FCharacter& Character : Layout.Characters)
				{
					FString Name;
					if (Character.Prim.Split(TEXT("/"), nullptr, &Name, ESearchCase::CaseSensitive, ESearchDir::FromEnd))
					{
						Names.Add(Name);
					}
				}
				return Names;
			}

			int32 GetNumChannels() const
			{
				return CopyTasks.Num() + NumSpaceChannels;
			}

		private:
			bool Gather()
			{
				ULevelSequence* Sequence = Request.Sequence;
				MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;
				if (!MovieScene)
				{
					Messages.Errors.Add(TEXT("Export needs a level sequence."));
					return false;
				}

				TArray<FGuid> Roots;
				for (const FGuid& Binding : Request.Bindings)
				{
					if (MovieScene->FindBinding(Binding))
					{
						Roots.AddUnique(FindCharacterRootBinding(*MovieScene, Binding));
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("Binding %s isn't in %s; it's skipped"), *Binding.ToString(), *Sequence->GetPathName()));
					}
				}

				// Containers are sized before copy tasks take pointers into them
				TArray<FGuid> ExportedRoots;
				for (const FGuid& Root : Roots)
				{
					bool bHasTracks = false;
					for (const FGuid& Binding : GetCharacterBindings(*MovieScene, Root))
					{
						bHasTracks |= !GetExportableTracks(*MovieScene, Binding).IsEmpty();
					}
					if (bHasTracks)
					{
						ExportedRoots.Add(Root);
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("'%s' has no Control Rig, Transform or Attach tracks; it isn't exported"), *MovieScene->GetObjectDisplayName(Root).ToString()));
					}
				}
				if (ExportedRoots.IsEmpty())
				{
					Messages.Errors.Add(TEXT("None of the bindings has Control Rig, Transform or Attach tracks to export."));
					return false;
				}

				Evaluator = MakeUnique<FSequenceEvaluator>(Request.World, Sequence);
				if (!Evaluator->IsValid())
				{
					Messages.Errors.Add(TEXT("Couldn't create a player to evaluate the sequence."));
					return false;
				}

				FillHeader();
				IndexRigTracks();
				IndexConstraintOrder();
				File.Characters.SetNum(ExportedRoots.Num());
				CharacterSources.SetNum(ExportedRoots.Num());
				for (int32 CharacterIndex = 0; CharacterIndex < ExportedRoots.Num(); ++CharacterIndex)
				{
					GatherCharacter(CharacterIndex, ExportedRoots[CharacterIndex]);
				}
				ResolveFileTargets();
				GatherAnimLayers();
				GatherGlobalTimeWarp();
				CopyKeys();
				GatherBakedRigs();
				return true;
			}

			void FillHeader()
			{
				FUSDAnimHeader& Header = File.Header;
				const ULevelSequence* Sequence = Request.Sequence;
				const FEngineVersion& EngineVersion = FEngineVersion::Current();
				Header.EngineVersion = EngineVersion.ToString();
				Header.EngineChangelist = static_cast<int32>(EngineVersion.GetChangelist());
				Header.Tool = GetToolName();
				Header.DateCreated = FDateTime::UtcNow();
				Header.DateModified = Header.DateCreated;
				Header.User = FPlatformProcess::UserName(false);
				Header.Machine = FPlatformProcess::ComputerName();
				Header.SequencePath = Sequence->GetPathName();
				Header.SequenceName = Sequence->GetName();
				Header.SequenceGuid = Sequence->GetPackage()->GetPersistentGuid();
				Header.DisplayRate = MovieScene->GetDisplayRate();
				Header.TickResolution = MovieScene->GetTickResolution();

				const TRange<FFrameNumber> PlaybackRange = MovieScene->GetPlaybackRange();
				Header.PlaybackStart = PlaybackRange.GetLowerBoundValue().Value;
				Header.PlaybackEnd = PlaybackRange.GetUpperBoundValue().Value;

				int32 StartFrame = 0;
				int32 EndFrame = 0;
				if (Options.bUseCustomFrameRange)
				{
					StartFrame = Options.StartFrame.Value;
					EndFrame = Options.EndFrame.Value;
				}
				else
				{
					StartFrame = FFrameRate::TransformTime(FFrameTime(PlaybackRange.GetLowerBoundValue()), Header.TickResolution, Header.DisplayRate).FloorToFrame().Value;
					// The playback range end is exclusive; the bake includes the frame it ends on
					EndFrame = FFrameRate::TransformTime(FFrameTime(PlaybackRange.GetUpperBoundValue()), Header.TickResolution, Header.DisplayRate).FloorToFrame().Value;
				}
				if (EndFrame < StartFrame)
				{
					Swap(StartFrame, EndFrame);
				}

				Header.BakeStartFrame = StartFrame;
				Header.BakeFrameStep = FMath::Max(1, Options.BakeFrameStep);
				Header.BakeFrameCount = (EndFrame - StartFrame) / Header.BakeFrameStep + 1;
				Header.ExportStart = DisplayFrameToTick(StartFrame);
				Header.ExportEnd = DisplayFrameToTick(EndFrame);
			}

			int32 DisplayFrameToTick(int32 DisplayFrame) const
			{
				return FFrameRate::TransformTime(FFrameTime(DisplayFrame), File.Header.DisplayRate, File.Header.TickResolution).RoundToFrame().Value;
			}

			static FString GetToolName()
			{
				const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT(UE_PLUGIN_NAME));
				return Plugin.IsValid() ? FString::Printf(TEXT("%s %s"), TEXT(UE_PLUGIN_NAME), *Plugin->GetDescriptor().VersionName) : FString(TEXT(UE_PLUGIN_NAME));
			}

			void IndexRigTracks()
			{
				const UMovieScene& ConstMovieScene = *MovieScene;
				for (const FMovieSceneBinding& Binding : ConstMovieScene.GetBindings())
				{
					TMap<FString, int32> TracksPerAsset;
					for (UMovieSceneTrack* Track : Binding.GetTracks())
					{
						const UMovieSceneControlRigParameterTrack* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(Track);
						UControlRig* ControlRig = RigTrack ? RigTrack->GetControlRig() : nullptr;
						if (!ControlRig)
						{
							continue;
						}
						FRigTrackInfo& Info = RigTracks.Add(ControlRig);
						Info.BindingGuid = Binding.GetObjectGuid();
						Info.Asset = GetRigAsset(*ControlRig);
						Info.TrackIndex = TracksPerAsset.FindOrAdd(Info.Asset)++;
					}
				}
			}

			void IndexConstraintOrder()
			{
				UWorld* World = Evaluator->GetWorld();
				if (!World)
				{
					return;
				}
				const TArray<TWeakObjectPtr<UTickableConstraint>> Constraints = FConstraintsManagerController::Get(World).GetAllConstraints(true);
				for (int32 Index = 0; Index < Constraints.Num(); ++Index)
				{
					if (const UTickableConstraint* Constraint = Constraints[Index].Get())
					{
						ConstraintOrder.Add(Constraint->GetFName(), Index);
					}
				}
				NextUnorderedConstraint = Constraints.Num();
			}

			UObject* FindFirstBoundObject(const FGuid& BindingGuid) const
			{
				const TArray<UObject*> Objects = Evaluator->FindBoundObjects(BindingGuid);
				return Objects.IsEmpty() ? nullptr : Objects[0];
			}

			void GatherCharacter(int32 CharacterIndex, const FGuid& RootBinding)
			{
				FUSDAnimCharacter& Character = File.Characters[CharacterIndex];
				FCharacterSource& Source = CharacterSources[CharacterIndex];
				Character.BindingGuid = RootBinding;
				Character.BindingName = MovieScene->GetObjectDisplayName(RootBinding).ToString();
				Character.bSpawnable = Evaluator->IsBoundToSpawnable(RootBinding);

				AActor* Actor = Cast<AActor>(FindFirstBoundObject(RootBinding));
				Source.Actor = Actor;
				if (Actor)
				{
					Character.ActorLabel = Actor->GetActorLabel();
					Character.ActorName = Actor->GetName();
					Character.ActorClassPath = Actor->GetClass()->GetPathName();
				}
				else
				{
					Messages.Warnings.Add(FString::Printf(TEXT("'%s' isn't bound to an actor right now, so its actor and baked data are left out"), *Character.BindingName));
					if (const FMovieSceneSpawnable* Spawnable = MovieScene->FindSpawnable(RootBinding))
					{
						Character.ActorClassPath = Spawnable->GetObjectTemplate() ? Spawnable->GetObjectTemplate()->GetClass()->GetPathName() : FString();
					}
					else if (const FMovieScenePossessable* Possessable = MovieScene->FindPossessable(RootBinding))
					{
						Character.ActorClassPath = Possessable->GetPossessedObjectClass() ? Possessable->GetPossessedObjectClass()->GetPathName() : FString();
					}
				}

				for (const TPair<FName, FMovieSceneObjectBindingIDs>& Tagged : MovieScene->AllTaggedBindings())
				{
					for (const FMovieSceneObjectBindingID& ID : Tagged.Value.IDs)
					{
						if (ID.GetGuid() == RootBinding)
						{
							Character.BindingTags.AddUnique(Tagged.Key.ToString());
						}
					}
				}

				TArray<TPair<FGuid, TArray<UMovieSceneTrack*>>> Components;
				for (const FGuid& Binding : GetCharacterBindings(*MovieScene, RootBinding))
				{
					TArray<UMovieSceneTrack*> Tracks = GetExportableTracks(*MovieScene, Binding);
					if (!Tracks.IsEmpty())
					{
						Components.Emplace(Binding, MoveTemp(Tracks));
					}
				}
				Character.Components.SetNum(Components.Num());
				Source.ComponentObjects.SetNum(Components.Num());
				for (int32 ComponentIndex = 0; ComponentIndex < Components.Num(); ++ComponentIndex)
				{
					GatherComponent(CharacterIndex, ComponentIndex, Components[ComponentIndex].Key, Components[ComponentIndex].Value);
				}
			}

			void GatherComponent(int32 CharacterIndex, int32 ComponentIndex, const FGuid& BindingGuid, const TArray<UMovieSceneTrack*>& Tracks)
			{
				FUSDAnimCharacter& Character = File.Characters[CharacterIndex];
				FUSDAnimComponent& Component = Character.Components[ComponentIndex];
				Component.BindingGuid = BindingGuid;

				UObject* BoundObject = FindFirstBoundObject(BindingGuid);
				CharacterSources[CharacterIndex].ComponentObjects[ComponentIndex] = BoundObject;
				if (BindingGuid == Character.BindingGuid)
				{
					Component.Kind = EUSDAnimComponentKind::ActorRoot;
					Component.Name = !Character.ActorLabel.IsEmpty() ? Character.ActorLabel : Character.BindingName;
					Component.ClassPath = Character.ActorClassPath;
				}
				else
				{
					Component.Kind = Cast<USkeletalMeshComponent>(BoundObject) ? EUSDAnimComponentKind::SkeletalMesh : EUSDAnimComponentKind::SceneComponent;
					Component.Name = BoundObject ? BoundObject->GetName() : MovieScene->GetObjectDisplayName(BindingGuid).ToString();
					Component.ClassPath = BoundObject ? BoundObject->GetClass()->GetPathName() : FString();
				}
				SetSkeletalMesh(Component, Cast<USkeletalMeshComponent>(BoundObject));

				Component.Tracks.SetNum(Tracks.Num());
				for (int32 TrackIndex = 0; TrackIndex < Tracks.Num(); ++TrackIndex)
				{
					if (UMovieSceneControlRigParameterTrack* RigTrack = Cast<UMovieSceneControlRigParameterTrack>(Tracks[TrackIndex]))
					{
						GatherControlRigTrack(CharacterIndex, ComponentIndex, TrackIndex, *RigTrack);
					}
					else if (UMovieScene3DTransformTrack* TransformTrack = Cast<UMovieScene3DTransformTrack>(Tracks[TrackIndex]))
					{
						GatherTransformTrack(*TransformTrack, Component.Tracks[TrackIndex]);
					}
					else if (UMovieScene3DAttachTrack* AttachTrack = Cast<UMovieScene3DAttachTrack>(Tracks[TrackIndex]))
					{
						GatherAttachTrack(*AttachTrack, Component.Tracks[TrackIndex]);
					}
				}
			}

			static void SetSkeletalMesh(FUSDAnimComponent& Component, const USkeletalMeshComponent* SkeletalMeshComponent)
			{
				const USkeletalMesh* Mesh = SkeletalMeshComponent ? SkeletalMeshComponent->GetSkeletalMeshAsset() : nullptr;
				if (Mesh && Component.SkeletalMeshPath.IsEmpty())
				{
					Component.SkeletalMeshPath = Mesh->GetPathName();
					const FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
					Component.SkeletonPath = EngineData.GetSkeleton() ? EngineData.GetSkeleton()->GetPathName() : FString();
				}
			}

			void FillTrackCommon(const UMovieSceneTrack& Track, FUSDAnimTrack& OutTrack) const
			{
				OutTrack.DisplayName = Track.GetDisplayName().ToString();
				OutTrack.bEvalDisabled = Track.IsEvalDisabled(false);
			}

			void FillSectionCommon(const UMovieSceneTrack& Track, UMovieSceneSection& Section, FUSDAnimSection& OutSection)
			{
				const int32 Row = Section.GetRowIndex();
				OutSection.RowIndex = Row;
				// Only a name the row was given, not the track name it falls back to
				if (const UMovieSceneNameableTrack* NameableTrack = Cast<UMovieSceneNameableTrack>(&Track))
				{
					const FString RowName = NameableTrack->GetTrackRowDisplayName(Row).ToString();
					OutSection.RowDisplayName = RowName != Track.GetDisplayName().ToString() ? RowName : FString();
				}
				OutSection.bActive = Section.IsActive();
				OutSection.bRowEvalDisabled = Track.IsRowEvalDisabled(Row, false);
				OutSection.bLocked = Section.IsLocked();
				const FOptionalMovieSceneBlendType BlendType = Section.GetBlendType();
				OutSection.BlendType = BlendType.IsValid() ? BlendType.Get() : EMovieSceneBlendType::Absolute;
				OutSection.CompletionMode = Section.EvalOptions.CompletionMode;
				OutSection.bHasStart = Section.HasStartFrame();
				OutSection.Start = OutSection.bHasStart ? Section.GetInclusiveStartFrame().Value : 0;
				OutSection.bHasEnd = Section.HasEndFrame();
				OutSection.End = OutSection.bHasEnd ? Section.GetExclusiveEndFrame().Value : 0;
				OutSection.bHasTimecode = Section.HasStartFrame() && Section.TimecodeSource.Timecode != FTimecode();
				OutSection.Timecode = OutSection.bHasTimecode ? Section.TimecodeSource.Timecode : FTimecode();
				OutSection.PreRoll = Section.GetPreRollFrames();
				OutSection.PostRoll = Section.GetPostRollFrames();
				OutSection.EaseIn = Section.Easing.GetEaseInDuration();
				OutSection.EaseOut = Section.Easing.GetEaseOutDuration();
				OutSection.bEaseInManual = Section.Easing.bManualEaseIn;
				OutSection.bEaseOutManual = Section.Easing.bManualEaseOut;
				OutSection.EaseInFunction = EasingFunctionName(Section.Easing.EaseIn);
				OutSection.EaseOutFunction = EasingFunctionName(Section.Easing.EaseOut);

				OutSection.LayerIndex = INDEX_NONE;
				ExportedSections.Add(&Section, &OutSection);

				const FMovieSceneTimeWarpVariant* TimeWarp = Section.GetTimeWarp();
				const bool bDefaultTimeWarp = !TimeWarp || (TimeWarp->GetType() == EMovieSceneTimeWarpType::FixedPlayRate && TimeWarp->AsFixedPlayRate() == 1.0);
				if (Options.bExportTimeWarps && !bDefaultTimeWarp)
				{
					OutSection.bHasTimeWarp = true;
					GatherTimeWarp(*TimeWarp, OutSection.TimeWarp);
				}
			}

			void GatherTimeWarp(const FMovieSceneTimeWarpVariant& Variant, FUSDAnimTimeWarp& OutTimeWarp)
			{
				const EMovieSceneTimeWarpType Type = Variant.GetType();
				OutTimeWarp.Variant = TimeWarpTypeName(Type);
				if (Type == EMovieSceneTimeWarpType::FixedPlayRate)
				{
					OutTimeWarp.Type = EUSDAnimTimeWarpType::FixedPlayRate;
					OutTimeWarp.FixedPlayRate = Variant.AsFixedPlayRate();
					return;
				}
				if (Type != EMovieSceneTimeWarpType::Custom)
				{
					OutTimeWarp.Type = EUSDAnimTimeWarpType::Unsupported;
					return;
				}

				UMovieSceneTimeWarpGetter* Getter = Variant.AsCustom();
				OutTimeWarp.Variant = Getter ? Getter->GetClass()->GetPathName() : FString();
				OutTimeWarp.bMuted = Getter && Getter->IsMuted();
				if (UMovieScenePlayRateCurve* PlayRateCurve = Cast<UMovieScenePlayRateCurve>(Getter))
				{
					OutTimeWarp.Type = EUSDAnimTimeWarpType::PlayRateCurve;
					OutTimeWarp.PlayRateAnchorMode = ToAnchorMode(PlayRateCurve->AnchorMode);
					OutTimeWarp.PlayRateStartFrame = PlayRateCurve->PlaybackStartFrame.Value;
					AddCopyTask(&PlayRateCurve->PlayRate, EUSDAnimChannelType::Double, OutTimeWarp.Curve, TEXT("PlayRate"));
				}
				else if (UMovieSceneTimeWarpCurve* TimeWarpCurve = Cast<UMovieSceneTimeWarpCurve>(Getter))
				{
					OutTimeWarp.Type = EUSDAnimTimeWarpType::TimeWarpCurve;
					AddCopyTask(&TimeWarpCurve->Channel, EUSDAnimChannelType::Double, OutTimeWarp.Curve, TEXT("TimeWarp"));
				}
				else
				{
					OutTimeWarp.Type = EUSDAnimTimeWarpType::Unsupported;
				}
			}

			void AddCopyTask(const FMovieSceneChannel* Source, EUSDAnimChannelType Type, FUSDAnimChannel& Target, const FString& Name)
			{
				Target.Name = Name;
				Target.Type = Type;
				CopyTasks.Add({ Source, Type, &Target });
			}

			/** Adds the channels the proxy has of one type, named by their meta data; returns false when one is missing. */
			template<typename ChannelType>
			bool AddProxyChannels(const UMovieSceneSection& Section, EUSDAnimChannelType Type, int32 FirstChannel, int32 NumChannels, TArray<FUSDAnimChannel>& OutChannels)
			{
				const FMovieSceneChannelProxy& Proxy = Section.GetChannelProxy();
				const TArrayView<ChannelType*> Channels = Proxy.GetChannels<ChannelType>();
				const TArrayView<const FMovieSceneChannelMetaData> MetaData = Proxy.GetMetaData<ChannelType>();
				if (FirstChannel < 0 || FirstChannel + NumChannels > Channels.Num() || FirstChannel + NumChannels > MetaData.Num())
				{
					return false;
				}
				OutChannels.SetNum(NumChannels);
				for (int32 Offset = 0; Offset < NumChannels; ++Offset)
				{
					AddCopyTask(Channels[FirstChannel + Offset], Type, OutChannels[Offset], MetaData[FirstChannel + Offset].Name.ToString());
				}
				return true;
			}

			void GatherControlRigTrack(int32 CharacterIndex, int32 ComponentIndex, int32 TrackIndex, UMovieSceneControlRigParameterTrack& Track)
			{
				FUSDAnimComponent& Component = File.Characters[CharacterIndex].Components[ComponentIndex];
				FUSDAnimTrack& OutTrack = Component.Tracks[TrackIndex];
				OutTrack.Kind = EUSDAnimTrackKind::ControlRig;
				FillTrackCommon(Track, OutTrack);
				OutTrack.PriorityOrder = Track.GetPriorityOrder();

				UControlRig* ControlRig = Track.GetControlRig();
				URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
				if (!Hierarchy)
				{
					Messages.Warnings.Add(FString::Printf(TEXT("Control Rig track '%s' has no Control Rig; its sections aren't exported"), *OutTrack.DisplayName));
					return;
				}
				FillRigIdentity(*ControlRig, *Hierarchy, OutTrack.Rig);
				SetSkeletalMesh(Component, Cast<USkeletalMeshComponent>(GetRigBoundComponent(ControlRig)));

				TArray<UMovieSceneControlRigParameterSection*> Sections;
				for (UMovieSceneSection* Section : Track.GetAllSections())
				{
					if (UMovieSceneControlRigParameterSection* RigSection = Cast<UMovieSceneControlRigParameterSection>(Section))
					{
						Sections.Add(RigSection);
					}
				}

				FRigRecord& Record = RigRecords.AddDefaulted_GetRef();
				Record.CharacterIndex = CharacterIndex;
				Record.ComponentIndex = ComponentIndex;
				Record.TrackIndex = TrackIndex;
				Record.ControlRig = ControlRig;

				OutTrack.Sections.SetNum(Sections.Num());
				for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
				{
					GatherControlRigSection(Track, *Sections[SectionIndex], *ControlRig, OutTrack.Sections[SectionIndex], Record);
				}
			}

			void FillRigIdentity(const UControlRig& ControlRig, const URigHierarchy& Hierarchy, FUSDAnimRigIdentity& OutRig) const
			{
				const FControlRigAssetStrongReference AssetReference = ControlRig.GetAssetReference();
				OutRig.Asset = AssetReference.ToSoftObjectPath().ToString();
				OutRig.ClassPath = ControlRig.GetClass()->GetPathName();
				const FRigVMVariant Variant = AssetReference.GetVariant();
				OutRig.VariantGuid = Variant.Guid;
				for (const FRigVMTag& Tag : Variant.Tags)
				{
					OutRig.VariantTags.Add(Tag.Name.ToString());
				}
				OutRig.bLayered = ControlRig.IsAdditive();
				OutRig.bModular = ControlRig.IsModularRig();
				OutRig.bNative = ControlRig.IsNativeRig();
				const FRigTrackInfo* TrackInfo = RigTracks.Find(&ControlRig);
				OutRig.TrackIndex = TrackInfo ? TrackInfo->TrackIndex : 0;
				OutRig.ControlsHash = ComputeControlsHash(Hierarchy, OutRig.ControlCount);
			}

			void GatherControlRigSection(const UMovieSceneControlRigParameterTrack& Track, UMovieSceneControlRigParameterSection& Section, UControlRig& ControlRig, FUSDAnimSection& OutSection, FRigRecord& Record)
			{
				FillSectionCommon(Track, Section, OutSection);
				OutSection.bHasTransformMask = true;
				OutSection.TransformMask = static_cast<int32>(Section.GetTransformMask().GetChannels());
				OutSection.bHasWeight = true;
				AddCopyTask(&Section.Weight, EUSDAnimChannelType::Float, OutSection.Weight, TEXT("Weight"));

				// Builds ControlChannelMap if the channel proxy has not been cached yet
				Section.GetChannelProxy();

				const TArray<UMovieSceneSection*>& TrackSections = Track.GetAllSections();
				const bool bFirstSection = !TrackSections.IsEmpty() && TrackSections[0] == &Section;
				if (!bFirstSection && !Section.GetSpaceChannels().IsEmpty())
				{
					Messages.Warnings.Add(FString::Printf(TEXT("A section of '%s' other than its first has space channels, which aren't exported"), *Track.GetDisplayName().ToString()));
				}

				// The section's unmasked controls, in channel order
				URigHierarchy* Hierarchy = ControlRig.GetHierarchy();
				TArray<TPair<FName, const FChannelMapInfo*>> Entries;
				for (const TPair<FName, FChannelMapInfo>& Pair : Section.ControlChannelMap)
				{
					if (!Section.GetControlNameMask(Pair.Key))
					{
						continue;
					}
					if (ControlRig.FindControl(Pair.Key))
					{
						Entries.Emplace(Pair.Key, &Pair.Value);
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("Control '%s' is in a section of '%s' but not in its rig; it's skipped"), *Pair.Key.ToString(), *Track.GetDisplayName().ToString()));
					}
				}
				Entries.Sort([](const TPair<FName, const FChannelMapInfo*>& A, const TPair<FName, const FChannelMapInfo*>& B)
				{
					return A.Value->ControlIndex < B.Value->ControlIndex;
				});

				OutSection.Controls.SetNum(Entries.Num());
				for (int32 ControlIndex = 0; ControlIndex < Entries.Num(); ++ControlIndex)
				{
					const FName ControlName = Entries[ControlIndex].Key;
					const FChannelMapInfo& ChannelInfo = *Entries[ControlIndex].Value;
					const FRigControlElement* Element = ControlRig.FindControl(ControlName);
					const FControlSettingsTopology& Settings = Hierarchy->GetControlSettingsTopology(Element);
					FUSDAnimControl& Control = OutSection.Controls[ControlIndex];

					Control.Name = ControlName.ToString();
					Control.ControlType = Settings.ControlType;
					Control.AnimationType = Settings.AnimationType;
					const FRigElementKey ParentKey = Hierarchy->GetFirstParent(Element->GetKey());
					Control.ParentName = ParentKey.IsValid() ? ParentKey.Name.ToString() : FString();
					Control.EnumPath = Settings.ControlEnum ? Settings.ControlEnum->GetPathName() : FString();

					const TOptional<EEulerRotationOrder> Override = Track.GetControlRotationOrderOverride(ControlName);
					const TOptional<EEulerRotationOrder> Authored = Track.GetControlRotationOrderAssetDefault(ControlName);
					Control.bHasRotationOrderOverride = Override.IsSet();
					Control.RotationOrderOverride = Override.Get(EEulerRotationOrder::XYZ);
					Control.bHasAuthoredRotationOrder = Authored.IsSet();
					Control.AuthoredRotationOrder = Authored.Get(EEulerRotationOrder::XYZ);
					const TOptional<EEulerRotationOrder> Effective = Override.IsSet() ? Override : Authored;
					if (IsTransformControl(Settings.ControlType) && Effective.IsSet() && Effective.GetValue() != FRigPreferredEulerAngles::DefaultRotationOrder)
					{
						Record.Reasons.FindOrAdd(ControlName) |= static_cast<int32>(EUSDAnimBakeReason::RotationOrder);
					}

					if (!AddControlChannels(ControlRig, Section, ControlName, ChannelInfo, Settings, Control))
					{
						Messages.Warnings.Add(FString::Printf(TEXT("Control '%s' of '%s' has channels missing from its section; its keys aren't exported"), *Control.Name, *Track.GetDisplayName().ToString()));
					}

					// Spaces of the track's first section only, the one Sequencer adds space channels to
					const FSpaceControlNameAndChannel* Space = bFirstSection ? Section.GetSpaceChannel(ControlName) : nullptr;
					if (Space)
					{
						Control.bHasSpaceChannel = true;
						CopySpaceChannel(Space->SpaceCurve, Control.SpaceChannel);
						++NumSpaceChannels;
						const bool bHasNonParentDefault = Control.SpaceChannel.bHasDefaultValue && Control.SpaceChannel.DefaultValue.Type != EUSDAnimSpaceType::Parent;
						if (!Control.SpaceChannel.Times.IsEmpty() || bHasNonParentDefault)
						{
							Record.Reasons.FindOrAdd(ControlName) |= static_cast<int32>(EUSDAnimBakeReason::Space);
						}
					}
				}

				GatherConstraints(Section.GetConstraintsChannels(), OutSection, &Record);
			}

			bool AddControlChannels(const UControlRig& ControlRig, const UMovieSceneControlRigParameterSection& Section, FName ControlName, const FChannelMapInfo& ChannelInfo,
				const FControlSettingsTopology& Settings, FUSDAnimControl& Control)
			{
				switch (Settings.ControlType)
				{
				case ERigControlType::Bool:
					return AddProxyChannels<FMovieSceneBoolChannel>(Section, EUSDAnimChannelType::Bool, ChannelInfo.ChannelIndex, 1, Control.Channels);
				case ERigControlType::Integer:
					return Settings.ControlEnum
						? AddProxyChannels<FMovieSceneByteChannel>(Section, EUSDAnimChannelType::Byte, ChannelInfo.ChannelIndex, 1, Control.Channels)
						: AddProxyChannels<FMovieSceneIntegerChannel>(Section, EUSDAnimChannelType::Integer, ChannelInfo.ChannelIndex, 1, Control.Channels);
				default:
				{
					const int32 NumFloatChannels = FControlRigSequencerHelpers::GetInfoAndNumFloatChannels(&ControlRig, ControlName, &Section).Value;
					return AddProxyChannels<FMovieSceneFloatChannel>(Section, EUSDAnimChannelType::Float, ChannelInfo.ChannelIndex, NumFloatChannels, Control.Channels);
				}
				}
			}

			void GatherConstraints(const TArray<FConstraintAndActiveChannel>& ConstraintChannels, FUSDAnimSection& OutSection, FRigRecord* Record)
			{
				// Only transform constraints are exported; a channel without one would write an empty constraint prim
				TArray<TPair<const FConstraintAndActiveChannel*, const UTickableTransformConstraint*>> Exported;
				for (const FConstraintAndActiveChannel& ConstraintChannel : ConstraintChannels)
				{
					const UTickableConstraint* TickableConstraint = ConstraintChannel.GetConstraint().Get();
					if (!TickableConstraint)
					{
						Messages.Warnings.Add(TEXT("A constraint channel has no constraint; it isn't exported"));
						continue;
					}
					const UTickableTransformConstraint* TransformConstraint = Cast<UTickableTransformConstraint>(TickableConstraint);
					if (!TransformConstraint)
					{
						Messages.Warnings.Add(FString::Printf(TEXT("Constraint '%s' isn't a transform constraint; it isn't exported"), *TickableConstraint->GetName()));
						continue;
					}
					Exported.Emplace(&ConstraintChannel, TransformConstraint);
				}

				OutSection.Constraints.SetNum(Exported.Num());
				for (int32 Index = 0; Index < Exported.Num(); ++Index)
				{
					const FConstraintAndActiveChannel& ConstraintChannel = *Exported[Index].Key;
					const UTickableTransformConstraint* TransformConstraint = Exported[Index].Value;
					FUSDAnimConstraint& Constraint = OutSection.Constraints[Index];
					Constraint.Order = Index;
					AddCopyTask(&ConstraintChannel.ActiveChannel, EUSDAnimChannelType::Bool, Constraint.Active, TEXT("Active"));

					Constraint.Name = TransformConstraint->GetName();
					Constraint.ClassPath = TransformConstraint->GetClass()->GetPathName();
					const int32* Order = ConstraintOrder.Find(TransformConstraint->GetFName());
					Constraint.EvaluationOrder = Order ? *Order : NextUnorderedConstraint++;
					FillConstraint(*TransformConstraint, Constraint);

					const UTransformableControlHandle* ChildControl = Cast<UTransformableControlHandle>(TransformConstraint->ChildTRSHandle);
					if (Record && ChildControl && ChildControl->ControlRig.Get() == Record->ControlRig)
					{
						Record->Reasons.FindOrAdd(ChildControl->ControlName) |= static_cast<int32>(EUSDAnimBakeReason::Constraint);
					}
				}
			}

			void FillConstraint(const UTickableTransformConstraint& TransformConstraint, FUSDAnimConstraint& Constraint)
			{
				Constraint.Type = ToConstraintType(static_cast<ETransformConstraintType>(TransformConstraint.GetType()));
				Constraint.bMaintainOffset = TransformConstraint.bMaintainOffset;
				Constraint.bDynamicOffset = TransformConstraint.bDynamicOffset;
				Constraint.Weight = TransformConstraint.Weight;

				if (const UTickableTranslationConstraint* Translation = Cast<UTickableTranslationConstraint>(&TransformConstraint))
				{
					Constraint.OffsetTranslation = Translation->OffsetTranslation;
					Constraint.AxisFilter = ToAxisFilter(Translation->AxisFilter);
				}
				else if (const UTickableRotationConstraint* Rotation = Cast<UTickableRotationConstraint>(&TransformConstraint))
				{
					Constraint.OffsetRotation = Rotation->OffsetRotation;
					Constraint.AxisFilter = ToAxisFilter(Rotation->AxisFilter);
				}
				else if (const UTickableScaleConstraint* Scale = Cast<UTickableScaleConstraint>(&TransformConstraint))
				{
					Constraint.OffsetScale = Scale->OffsetScale;
					Constraint.AxisFilter = ToAxisFilter(Scale->AxisFilter);
				}
				else if (const UTickableParentConstraint* Parent = Cast<UTickableParentConstraint>(&TransformConstraint))
				{
					Constraint.OffsetTranslation = Parent->OffsetTransform.GetTranslation();
					Constraint.OffsetRotation = Parent->OffsetTransform.GetRotation();
					Constraint.OffsetScale = Parent->OffsetTransform.GetScale3D();
					Constraint.TranslationFilter = ToAxisFilter(Parent->TransformFilter.TranslationFilter);
					Constraint.RotationFilter = ToAxisFilter(Parent->TransformFilter.RotationFilter);
					Constraint.ScaleFilter = ToAxisFilter(Parent->TransformFilter.ScaleFilter);
					Constraint.bScaling = Parent->IsScalingEnabled();
				}
				else if (const UTickableLookAtConstraint* LookAt = Cast<UTickableLookAtConstraint>(&TransformConstraint))
				{
					// Reads the protected Axis through its property
					const FStructProperty* AxisProperty = FindFProperty<FStructProperty>(UTickableLookAtConstraint::StaticClass(), TEXT("Axis"));
					if (AxisProperty && AxisProperty->Struct == TBaseStructure<FVector>::Get())
					{
						Constraint.LookAtAxis = *AxisProperty->ContainerPtrToValuePtr<FVector>(LookAt);
					}
					else
					{
						Messages.Warnings.Add(FString::Printf(TEXT("LookAt constraint '%s' has no Axis property to export"), *Constraint.Name));
					}
				}

				Constraint.Child = DescribeHandle(TransformConstraint.ChildTRSHandle);
				Constraint.Parent = DescribeHandle(TransformConstraint.ParentTRSHandle);
			}

			FUSDAnimTarget DescribeHandle(const UTransformableHandle* Handle) const
			{
				FUSDAnimTarget Result;
				if (!Handle)
				{
					return Result;
				}
				Result.BindingGuid = Handle->ConstraintBindingID.GetGuid();
				Result.BindingSpace = GetBindingSpace(Handle->ConstraintBindingID);

				const UObject* Target = nullptr;
				if (const UTransformableControlHandle* ControlHandle = Cast<UTransformableControlHandle>(Handle))
				{
					Result.Kind = EUSDAnimTargetKind::Control;
					Result.ControlName = ControlHandle->ControlName.ToString();
					if (UControlRig* HandleRig = ControlHandle->ControlRig.Get())
					{
						if (const FRigTrackInfo* TrackInfo = RigTracks.Find(HandleRig))
						{
							Result.BindingGuid = TrackInfo->BindingGuid;
							Result.ControlRigAsset = TrackInfo->Asset;
							Result.ControlRigTrackIndex = TrackInfo->TrackIndex;
						}
						else
						{
							Result.ControlRigAsset = GetRigAsset(*HandleRig);
						}
						Target = GetRigBoundComponent(HandleRig);
					}
				}
				else if (const UTransformableComponentHandle* ComponentHandle = Cast<UTransformableComponentHandle>(Handle))
				{
					Result.Kind = EUSDAnimTargetKind::Component;
					Result.SocketName = ComponentHandle->SocketName.IsNone() ? FString() : ComponentHandle->SocketName.ToString();
					Target = ComponentHandle->Component.Get();
				}

				// The binding's object, for handles whose object isn't resolved
				if (!Target && Result.BindingGuid.IsValid())
				{
					Target = FindFirstBoundObject(Result.BindingGuid);
				}
				if (Target)
				{
					Result.ActorLabel = GetActorLabel(Target);
					const UActorComponent* TargetComponent = Cast<UActorComponent>(Target);
					if (Result.Kind == EUSDAnimTargetKind::Component && TargetComponent)
					{
						Result.ComponentName = TargetComponent->GetName();
					}
				}
				return Result;
			}

			void GatherTransformTrack(UMovieScene3DTransformTrack& Track, FUSDAnimTrack& OutTrack)
			{
				OutTrack.Kind = EUSDAnimTrackKind::Transform;
				FillTrackCommon(Track, OutTrack);

				TArray<UMovieScene3DTransformSection*> Sections;
				for (UMovieSceneSection* Section : Track.GetAllSections())
				{
					if (UMovieScene3DTransformSection* TransformSection = Cast<UMovieScene3DTransformSection>(Section))
					{
						Sections.Add(TransformSection);
					}
				}

				OutTrack.Sections.SetNum(Sections.Num());
				for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
				{
					UMovieScene3DTransformSection& Section = *Sections[SectionIndex];
					FUSDAnimSection& OutSection = OutTrack.Sections[SectionIndex];
					FillSectionCommon(Track, Section, OutSection);
					OutSection.bHasTransformMask = true;
					OutSection.TransformMask = static_cast<int32>(Section.GetMask().GetChannels());
					OutSection.bQuaternionInterpolation = Section.GetUseQuaternionInterpolation();
					OutSection.bHasWeight = true;
					AddCopyTask(Section.GetWeightChannel(), EUSDAnimChannelType::Float, OutSection.Weight, TEXT("Weight"));

					const int32 NumDoubleChannels = Section.GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>().Num();
					if (!AddProxyChannels<FMovieSceneDoubleChannel>(Section, EUSDAnimChannelType::Double, 0, NumDoubleChannels, OutSection.Channels))
					{
						Messages.Warnings.Add(FString::Printf(TEXT("A section of '%s' has channels without names; its keys aren't exported"), *OutTrack.DisplayName));
					}

					const IMovieSceneConstrainedSection& ConstrainedSection = Section;
					GatherConstraints(ConstrainedSection.GetConstraintsChannels(), OutSection, nullptr);
				}
			}

			void GatherAttachTrack(UMovieScene3DAttachTrack& Track, FUSDAnimTrack& OutTrack)
			{
				OutTrack.Kind = EUSDAnimTrackKind::Attach;
				FillTrackCommon(Track, OutTrack);

				TArray<UMovieScene3DAttachSection*> Sections;
				for (UMovieSceneSection* Section : Track.GetAllSections())
				{
					if (UMovieScene3DAttachSection* AttachSection = Cast<UMovieScene3DAttachSection>(Section))
					{
						Sections.Add(AttachSection);
					}
				}

				OutTrack.Sections.SetNum(Sections.Num());
				for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
				{
					UMovieScene3DAttachSection& Section = *Sections[SectionIndex];
					FUSDAnimSection& OutSection = OutTrack.Sections[SectionIndex];
					FillSectionCommon(Track, Section, OutSection);

					FUSDAnimAttach& Attach = OutSection.Attach;
					FUSDAnimTarget& Parent = Attach.Parent;
					Parent.Kind = EUSDAnimTargetKind::Component;
					Parent.BindingGuid = Section.GetConstraintBindingID().GetGuid();
					Parent.BindingSpace = GetBindingSpace(Section.GetConstraintBindingID());
					Parent.ComponentName = Section.AttachComponentName.IsNone() ? FString() : Section.AttachComponentName.ToString();
					Parent.SocketName = Section.AttachSocketName.IsNone() ? FString() : Section.AttachSocketName.ToString();
					Parent.ActorLabel = GetActorLabel(FindFirstBoundObject(Parent.BindingGuid));
					Attach.AttachLocationRule = ToAttachRule(Section.AttachmentLocationRule);
					Attach.AttachRotationRule = ToAttachRule(Section.AttachmentRotationRule);
					Attach.AttachScaleRule = ToAttachRule(Section.AttachmentScaleRule);
					Attach.DetachLocationRule = ToDetachRule(Section.DetachmentLocationRule);
					Attach.DetachRotationRule = ToDetachRule(Section.DetachmentRotationRule);
					Attach.DetachScaleRule = ToDetachRule(Section.DetachmentScaleRule);
				}
			}

			template<typename FunctionType>
			void ForEachTarget(FunctionType&& Function)
			{
				for (FUSDAnimCharacter& Character : File.Characters)
				{
					for (FUSDAnimComponent& Component : Character.Components)
					{
						for (FUSDAnimTrack& Track : Component.Tracks)
						{
							for (FUSDAnimSection& Section : Track.Sections)
							{
								for (FUSDAnimConstraint& Constraint : Section.Constraints)
								{
									Function(Constraint.Child);
									Function(Constraint.Parent);
								}
								if (Track.Kind == EUSDAnimTrackKind::Attach)
								{
									Function(Section.Attach.Parent);
								}
							}
						}
					}
				}
			}

			/** Points targets whose binding was exported at their character, component and rig track in the file. */
			void ResolveFileTargets()
			{
				TMap<FGuid, TPair<int32, int32>> BindingIndices;
				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					const FUSDAnimCharacter& Character = File.Characters[CharacterIndex];
					BindingIndices.Add(Character.BindingGuid, TPair<int32, int32>(CharacterIndex, INDEX_NONE));
					for (int32 ComponentIndex = 0; ComponentIndex < Character.Components.Num(); ++ComponentIndex)
					{
						BindingIndices.Add(Character.Components[ComponentIndex].BindingGuid, TPair<int32, int32>(CharacterIndex, ComponentIndex));
					}
				}

				ForEachTarget([this, &BindingIndices](FUSDAnimTarget& Target)
				{
					const TPair<int32, int32>* Indices = BindingIndices.Find(Target.BindingGuid);
					if (!Indices)
					{
						return;
					}
					Target.FileCharacterIndex = Indices->Key;
					Target.FileComponentIndex = Indices->Value;
					if (Target.Kind != EUSDAnimTargetKind::Control || Indices->Value == INDEX_NONE)
					{
						return;
					}
					const TArray<FUSDAnimTrack>& Tracks = File.Characters[Indices->Key].Components[Indices->Value].Tracks;
					for (int32 TrackIndex = 0; TrackIndex < Tracks.Num(); ++TrackIndex)
					{
						const FUSDAnimTrack& Track = Tracks[TrackIndex];
						if (Track.Kind == EUSDAnimTrackKind::ControlRig && Track.Rig.Asset == Target.ControlRigAsset && Track.Rig.TrackIndex == Target.ControlRigTrackIndex)
						{
							Target.FileTrackIndex = TrackIndex;
							break;
						}
					}
				});
			}

			/** The anim layers that hold an exported section, read through the Control Rig library from the sequence open in Sequencer. */
			void GatherAnimLayers()
			{
				if (!Options.bExportAnimLayers)
				{
					return;
				}
				const TSharedPtr<ISequencer> Sequencer = Evaluator->GetSequencer();
				if (!Sequencer.IsValid() || ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer() != Sequencer)
				{
					if (HasAnimLayerData(*Request.Sequence))
					{
						Messages.Warnings.Add(TEXT("The sequence's anim layers are exported only when it's open in Sequencer; its sections keep their rows, blend types and row names"));
					}
					return;
				}

				const int32 NumLayers = UControlRigSequencerEditorLibrary::GetAnimLayers(false).Num();
				for (int32 LayerIndex = 0; LayerIndex < NumLayers; ++LayerIndex)
				{
					TArray<FUSDAnimSection*> LayerSections;
					for (const UMovieSceneSection* Section : UControlRigSequencerEditorLibrary::GetAnimLayerSections(LayerIndex))
					{
						if (FUSDAnimSection** FileSection = ExportedSections.Find(Section))
						{
							LayerSections.Add(*FileSection);
						}
					}
					if (LayerSections.IsEmpty())
					{
						continue;
					}

					const FControlRigAnimLayerProperties Properties = UControlRigSequencerEditorLibrary::GetAnimLayerProperties(LayerIndex);
					FUSDAnimLayer& Layer = File.Layers.AddDefaulted_GetRef();
					Layer.Name = Properties.Name;
					Layer.Index = LayerIndex;
					Layer.Type = ToLayerType(Properties.Type);
					Layer.bActive = Properties.bActive;
					Layer.bLocked = Properties.bLock;
					Layer.Weight = Properties.Weight;
					Layer.bKeyed = Properties.bKeyed;
					for (FUSDAnimSection* FileSection : LayerSections)
					{
						FileSection->LayerIndex = File.Layers.Num() - 1;
					}
				}
			}

			void GatherGlobalTimeWarp()
			{
				UMovieSceneTimeWarpTrack* Track = Options.bExportTimeWarps ? MovieScene->FindTrack<UMovieSceneTimeWarpTrack>() : nullptr;
				if (!Track)
				{
					return;
				}
				// The section the track evaluates, as UMovieSceneTimeWarpTrack::GenerateTransform picks it: the first active one on an enabled row
				UMovieSceneSection* Evaluated = nullptr;
				UMovieSceneSection* First = nullptr;
				int32 NumWithWarp = 0;
				for (UMovieSceneSection* Section : Track->GetAllSections())
				{
					if (!Section || !Section->GetTimeWarp())
					{
						continue;
					}
					++NumWithWarp;
					First = First ? First : Section;
					if (!Evaluated && Section->IsActive() && !Track->IsRowEvalDisabled(Section->GetRowIndex()))
					{
						Evaluated = Section;
					}
				}
				// With no section evaluated, the first is exported muted
				UMovieSceneSection* Exported = Evaluated ? Evaluated : First;
				if (!Exported)
				{
					return;
				}
				if (NumWithWarp > 1)
				{
					Messages.Warnings.Add(TEXT("The time warp track has more than one section; only the one it evaluates is exported"));
				}
				File.bHasGlobalTimeWarp = true;
				GatherTimeWarp(*Exported->GetTimeWarp(), File.GlobalTimeWarp);
				File.GlobalTimeWarp.bMuted |= !Evaluated || Track->IsEvalDisabled(false) || !Track->IsTimeWarpActive();
			}

			void CopyKeys()
			{
				ParallelFor(TEXT("SequencerAnimUSD.ExportKeys"), CopyTasks.Num(), 1, [this](int32 Index)
				{
					const FCopyTask& Task = CopyTasks[Index];
					switch (Task.Type)
					{
					case EUSDAnimChannelType::Float:
						CopyFromChannel(*static_cast<const FMovieSceneFloatChannel*>(Task.Source), *Task.Target);
						break;
					case EUSDAnimChannelType::Double:
						CopyFromChannel(*static_cast<const FMovieSceneDoubleChannel*>(Task.Source), *Task.Target);
						break;
					case EUSDAnimChannelType::Bool:
						CopyFromChannel(*static_cast<const FMovieSceneBoolChannel*>(Task.Source), *Task.Target);
						break;
					case EUSDAnimChannelType::Byte:
						CopyFromChannel(*static_cast<const FMovieSceneByteChannel*>(Task.Source), *Task.Target);
						break;
					case EUSDAnimChannelType::Integer:
						CopyFromChannel(*static_cast<const FMovieSceneIntegerChannel*>(Task.Source), *Task.Target);
						break;
					}
				}, Schema::IsParallelIOEnabled() ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread);
			}

			/** One baked rig per exported Control Rig track, with every control, or only those with a reason without bBakeControls. */
			void GatherBakedRigs()
			{
				struct FPendingBake
				{
					const FRigRecord* Record = nullptr;
					int32 RigIndex = INDEX_NONE;
					TArray<int32> ElementIndices;
				};
				TArray<FPendingBake> Pending;

				const int32 NumSamples = File.Header.BakeFrameCount;
				for (const FRigRecord& Record : RigRecords)
				{
					const URigHierarchy* Hierarchy = Record.ControlRig->GetHierarchy();
					FUSDAnimBakedRig BakedRig;
					BakedRig.TrackIndex = Record.TrackIndex;
					TArray<int32> ElementIndices;
					for (const FRigControlElement* Element : Hierarchy->GetControlElements())
					{
						const FControlSettingsTopology& Settings = Hierarchy->GetControlSettingsTopology(Element);
						const bool bTransform = IsTransformControl(Settings.ControlType);
						// Skips visual cues and transform-type animation channels
						if (Settings.AnimationType == ERigControlAnimationType::VisualCue || (bTransform && Settings.AnimationType == ERigControlAnimationType::AnimationChannel))
						{
							continue;
						}
						int32 Reasons = Record.Reasons.FindRef(Element->GetFName());
						if (Options.bBakeControls)
						{
							Reasons |= static_cast<int32>(EUSDAnimBakeReason::User);
						}
						if (Reasons == 0)
						{
							continue;
						}

						FUSDAnimBakedControl& Control = BakedRig.Controls.AddDefaulted_GetRef();
						Control.Name = Element->GetName();
						Control.ControlType = Settings.ControlType;
						Control.BakeReasons = Reasons;
						if (bTransform)
						{
							Control.WorldTransforms.Init(FTransform::Identity, NumSamples);
						}
						else
						{
							Control.Values.Init(FVector2D::ZeroVector, NumSamples);
						}
						ElementIndices.Add(Element->GetIndex());
					}
					if (BakedRig.Controls.IsEmpty())
					{
						continue;
					}
					BakedRig.ComponentTransforms.Init(FTransform::Identity, NumSamples);

					TArray<FUSDAnimBakedRig>& BakedRigs = File.Characters[Record.CharacterIndex].Components[Record.ComponentIndex].BakedRigs;
					Pending.Add({ &Record, BakedRigs.Add(MoveTemp(BakedRig)), MoveTemp(ElementIndices) });
				}

				// Pointers into the model once every baked rig is in place
				for (FPendingBake& PendingBake : Pending)
				{
					FRigBake& RigBake = RigBakes.AddDefaulted_GetRef();
					RigBake.ControlRig = PendingBake.Record->ControlRig;
					RigBake.BoundComponent = GetRigBoundComponent(PendingBake.Record->ControlRig);
					RigBake.Out = &File.Characters[PendingBake.Record->CharacterIndex].Components[PendingBake.Record->ComponentIndex].BakedRigs[PendingBake.RigIndex];
					RigBake.ElementIndices = MoveTemp(PendingBake.ElementIndices);
				}
			}

			void AddPublicSources(const UE::FUsdStage& Stage, FPublicBaker& PublicBaker)
			{
				for (int32 CharacterIndex = 0; CharacterIndex < File.Characters.Num(); ++CharacterIndex)
				{
					const FStageLayout::FCharacter& CharacterLayout = Layout.Characters[CharacterIndex];
					const FCharacterSource& Source = CharacterSources[CharacterIndex];
					const AActor* Actor = Source.Actor.Get();
					const USceneComponent* Root = Actor ? Actor->GetRootComponent() : nullptr;
					if (CharacterLayout.Prim.IsEmpty() || !Root)
					{
						continue;
					}
					if (Options.bExportTransforms)
					{
						PublicBaker.AddTransform(CharacterLayout.Prim, *Root, nullptr);
					}

					TSet<const USkeletalMeshComponent*> BakedSkeletalMeshes;
					for (int32 ComponentIndex = 0; ComponentIndex < CharacterLayout.Components.Num(); ++ComponentIndex)
					{
						const FString& PublicPrim = CharacterLayout.Components[ComponentIndex].PublicPrim;
						USceneComponent* SceneComponent = Cast<USceneComponent>(Source.ComponentObjects[ComponentIndex].Get());
						if (PublicPrim.IsEmpty() || PublicPrim == CharacterLayout.Prim || !SceneComponent)
						{
							continue;
						}
						if (Options.bExportTransforms)
						{
							PublicBaker.AddTransform(PublicPrim, *SceneComponent, Root);
						}
						if (USkeletalMeshComponent* SkeletalMesh = Cast<USkeletalMeshComponent>(SceneComponent))
						{
							AddSkeletalMesh(PublicBaker, PublicPrim, *SkeletalMesh);
							BakedSkeletalMeshes.Add(SkeletalMesh);
						}
					}

					// Skeletal meshes without a prim of their own: those of rigs, such as a Control Rig on the actor binding, then every other one of the actor
					TArray<USkeletalMeshComponent*> UnhostedSkeletalMeshes;
					for (const FRigRecord& Record : RigRecords)
					{
						if (Record.CharacterIndex == CharacterIndex)
						{
							UnhostedSkeletalMeshes.Add(Cast<USkeletalMeshComponent>(GetRigBoundComponent(Record.ControlRig)));
						}
					}
					TArray<USkeletalMeshComponent*> ActorSkeletalMeshes;
					Actor->GetComponents(ActorSkeletalMeshes);
					UnhostedSkeletalMeshes.Append(ActorSkeletalMeshes);
					for (USkeletalMeshComponent* SkeletalMesh : UnhostedSkeletalMeshes)
					{
						if (!SkeletalMesh || SkeletalMesh->GetOwner() != Actor || BakedSkeletalMeshes.Contains(SkeletalMesh))
						{
							continue;
						}
						BakedSkeletalMeshes.Add(SkeletalMesh);
						if (!Options.bExportSkeleton && !Options.bExportCurves)
						{
							continue;
						}
						const FString HostPrim = DefineSkelRoot(Stage, CharacterLayout.Prim, SkeletalMesh->GetName());
						if (HostPrim.IsEmpty())
						{
							Messages.Warnings.Add(FString::Printf(TEXT("Couldn't create a SkelRoot prim for '%s'"), *SkeletalMesh->GetName()));
							continue;
						}
						if (Options.bExportTransforms)
						{
							PublicBaker.AddTransform(HostPrim, *SkeletalMesh, Root);
						}
						AddSkeletalMesh(PublicBaker, HostPrim, *SkeletalMesh);
					}
				}
			}

			void AddSkeletalMesh(FPublicBaker& PublicBaker, const FString& HostPrim, USkeletalMeshComponent& SkeletalMesh)
			{
				if (Options.bExportSkeleton || Options.bExportCurves)
				{
					PublicBaker.AddSkeletalMesh(HostPrim, SkeletalMesh, Options.bExportSkeleton, Options.bExportCurves, Messages);
				}
			}

			/** One sequence evaluation per baked frame, after which every rig and public source is read. */
			bool Bake(FPublicBaker& PublicBaker)
			{
				const FUSDAnimHeader& Header = File.Header;
				if (RigBakes.IsEmpty() && PublicBaker.IsEmpty())
				{
					return true;
				}

				Evaluator->SetFrameStep(Header.BakeFrameStep);
				const float DeltaTime = Evaluator->GetFrameDeltaTime();
				FScopedSlowTask SlowTask(static_cast<float>(Header.BakeFrameCount), LOCTEXT("Baking", "Baking USD animation"));
				SlowTask.MakeDialogDelayed(1.f, true);
				for (int32 FrameIndex = 0; FrameIndex < Header.BakeFrameCount; ++FrameIndex)
				{
					if (SlowTask.ShouldCancel())
					{
						Messages.Errors.Add(TEXT("The export was canceled."));
						return false;
					}
					SlowTask.EnterProgressFrame();
					Evaluator->EvaluateAtTick(Header.GetBakeTime(FrameIndex));
					SampleRigs(FrameIndex, DeltaTime);
					PublicBaker.Sample(FrameIndex);
				}
				return true;
			}

			void SampleRigs(int32 FrameIndex, float DeltaTime)
			{
				for (FRigBake& RigBake : RigBakes)
				{
					UControlRig* ControlRig = RigBake.ControlRig.Get();
					if (!ControlRig)
					{
						continue;
					}
					if (ControlRig->IsAdditive())
					{
						ControlRig->EvaluateSkeletalMeshComponent(DeltaTime);
					}
					else
					{
						ControlRig->SetDeltaTime(DeltaTime);
						ControlRig->Evaluate_AnyThread();
					}

					const URigHierarchy* Hierarchy = ControlRig->GetHierarchy();
					const USceneComponent* BoundComponent = RigBake.BoundComponent.Get();
					const FTransform ComponentTransform = BoundComponent ? BoundComponent->GetComponentTransform() : FTransform::Identity;
					RigBake.Out->ComponentTransforms[FrameIndex] = ComponentTransform;
					for (int32 Index = 0; Index < RigBake.ElementIndices.Num(); ++Index)
					{
						FUSDAnimBakedControl& Control = RigBake.Out->Controls[Index];
						const int32 ElementIndex = RigBake.ElementIndices[Index];
						if (IsTransformControl(Control.ControlType))
						{
							Control.WorldTransforms[FrameIndex] = Hierarchy->GetGlobalTransformByIndex(ElementIndex, false) * ComponentTransform;
							continue;
						}

						const FRigControlValue Value = Hierarchy->GetControlValue(ElementIndex);
						switch (Control.ControlType)
						{
						case ERigControlType::Bool:
							Control.Values[FrameIndex] = FVector2D(Value.Get<bool>() ? 1.0 : 0.0, 0.0);
							break;
						case ERigControlType::Integer:
							Control.Values[FrameIndex] = FVector2D(Value.Get<int32>(), 0.0);
							break;
						case ERigControlType::Vector2D:
						{
							const FVector3f Vector = Value.Get<FVector3f>();
							Control.Values[FrameIndex] = FVector2D(Vector.X, Vector.Y);
							break;
						}
						default:
							Control.Values[FrameIndex] = FVector2D(Value.Get<float>(), 0.0);
							break;
						}
					}
				}
			}

			const FExportRequest& Request;
			const FUSDAnimExportOptions& Options;
			FUSDAnimFile& File;
			FUSDAnimMessages& Messages;

			UMovieScene* MovieScene = nullptr;
			TUniquePtr<FSequenceEvaluator> Evaluator;
			TArray<FCharacterSource> CharacterSources;
			TMap<const UControlRig*, FRigTrackInfo> RigTracks;
			TMap<FName, int32> ConstraintOrder;
			int32 NextUnorderedConstraint = 0;
			TArray<FRigRecord> RigRecords;
			TArray<FRigBake> RigBakes;
			TArray<FCopyTask> CopyTasks;
			int32 NumSpaceChannels = 0;
			FStageLayout Layout;

			/** The file section of each exported section, to link them to their anim layers. */
			TMap<const UMovieSceneSection*, FUSDAnimSection*> ExportedSections;
		};
	}

	FGuid FindCharacterRootBinding(UMovieScene& MovieScene, const FGuid& BindingGuid)
	{
		// Walks possessable parents; a legacy spawnable has no parent and ends the walk
		FGuid Current = BindingGuid;
		// Bounded against a corrupt parent cycle
		for (int32 Depth = 0; Depth < 64; ++Depth)
		{
			if (MovieScene.FindSpawnable(Current))
			{
				break;
			}
			const FMovieScenePossessable* Possessable = MovieScene.FindPossessable(Current);
			if (!Possessable || !Possessable->GetParent().IsValid())
			{
				break;
			}
			Current = Possessable->GetParent();
		}
		return Current;
	}

	TArray<FGuid> GetCharacterBindings(UMovieScene& MovieScene, const FGuid& RootBinding)
	{
		TArray<FGuid> Bindings;
		Bindings.Add(RootBinding);
		for (int32 Index = 0; Index < MovieScene.GetPossessableCount(); ++Index)
		{
			const FMovieScenePossessable& Possessable = MovieScene.GetPossessable(Index);
			if (Possessable.GetParent() == RootBinding)
			{
				Bindings.Add(Possessable.GetGuid());
			}
		}
		return Bindings;
	}

	bool HasExportableTracks(UMovieScene& MovieScene, const FGuid& BindingGuid)
	{
		if (!BindingGuid.IsValid())
		{
			return false;
		}
		const FGuid RootBinding = FindCharacterRootBinding(MovieScene, BindingGuid);
		for (const FGuid& Binding : GetCharacterBindings(MovieScene, RootBinding))
		{
			if (!ExporterPrivate::GetExportableTracks(MovieScene, Binding).IsEmpty())
			{
				return true;
			}
		}
		return false;
	}

	FUSDAnimResult ExportToFile(const FExportRequest& Request, const FString& FilePath)
	{
		FUSDAnimResult Result;
		Result.FilePath = FilePath;

		// USD SDK errors go to the Message Log, as in Epic's USD exporters
		FScopedUsdMessageLog UsdMessageLog;
		FUSDAnimFile File;
		ExporterPrivate::FExporter Exporter(Request, File, Result.Messages);
		Result.bSuccess = Exporter.Run(FilePath);
		Result.Header = File.Header;
		Result.Header.CharacterNames = Exporter.GetCharacterNames();
		Result.NumChannels = Exporter.GetNumChannels();
		for (const FUSDAnimCharacter& Character : File.Characters)
		{
			for (const FUSDAnimComponent& Component : Character.Components)
			{
				for (const FUSDAnimBakedRig& BakedRig : Component.BakedRigs)
				{
					Result.NumBakedControls += BakedRig.Controls.Num();
				}
			}
		}
		return Result;
	}

	void LogResult(const TCHAR* Operation, const FUSDAnimResult& Result, bool bLogErrors)
	{
		for (const FString& Info : Result.Messages.Infos)
		{
			UE_LOGF(LogSequencerAnimUSD, Log, "%ls '%ls': %ls", Operation, *Result.FilePath, *Info);
		}
		for (const FString& Warning : Result.Messages.Warnings)
		{
			UE_LOGF(LogSequencerAnimUSD, Warning, "%ls '%ls': %ls", Operation, *Result.FilePath, *Warning);
		}
		if (!bLogErrors)
		{
			return;
		}
		for (const FString& Error : Result.Messages.Errors)
		{
			UE_LOGF(LogSequencerAnimUSD, Error, "%ls '%ls': %ls", Operation, *Result.FilePath, *Error);
		}
	}
}

#undef LOCTEXT_NAMESPACE
