// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TakeRecorderActorSource.h"
#include "Styling/SlateIconFinder.h"
#include "MovieScene.h"
#include "MovieSceneBindingReferences.h"
#include "MovieSceneObjectBindingID.h"
#include "MovieSceneSignedObject.h"
#include "MovieSceneTimeHelpers.h"
#include "LevelSequence.h"
#include "Features/IModularFeatures.h"
#include "Misc/App.h"
#include "Misc/FrameNumber.h"
#include "Misc/FrameRate.h"
#include "Misc/QualifiedFrameTime.h"
#include "Misc/ScopedSlowTask.h"
#include "Misc/Timecode.h"
#include "TakeRecorderSource.h"
#include "TakeRecorderSources.h"
#include "TakeRecorderSourcesUtils.h"
#include "Recorder/TakeRecorderParameters.h"
#include "TakeRecorderSettings.h"
#include "TakesCoreLog.h"
#include "TakesUtils.h"
#include "TakeMetaData.h"
#include "Trace/TakeSourcesTracing.h"
#include "MovieSceneFolder.h"
#include "Serializers/MovieSceneManifestSerialization.h"
#include "Bindings/MovieSceneSpawnableBinding.h"
#include "ActorSequenceInformation.h"
#include "Templates/Function.h"
#include "Templates/UnrealTemplate.h"
#include "Algo/Reverse.h"
#include "Containers/AllowShrinking.h"
#include "Containers/ArrayView.h"
#include "MovieSceneSpawnableAnnotation.h"

#include "Engine/Engine.h"
#include "Engine/EngineTypes.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/MovementComponent.h"
#include "Camera/CameraComponent.h"
#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Templates/Casts.h"
#include "UObject/Object.h"
#include "UObject/UObjectBaseUtility.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

#include "TrackRecorders/IMovieSceneTrackRecorderFactory.h"
#include "TrackRecorders/MovieSceneTrackRecorder.h"
#include "TrackRecorders/MovieScenePropertyTrackRecorder.h"
#include "TrackRecorders/MovieScene3DAttachTrackRecorder.h"
#include "TrackRecorders/MovieSceneAnimationTrackRecorder.h"
#include "TrackRecorders/MovieSceneAnimationTrackRecorderSettings.h"
#include "TrackRecorders/MovieScene3DTransformTrackRecorder.h"
#include "TrackRecorders/MovieSceneTrackRecorderSettings.h"

#include "MovieSceneTakeTrack.h"
#include "MovieSceneTakeSettings.h"
#include "Tracks/MovieSceneSpawnTrack.h"
#include "Tracks/MovieScene3DAttachTrack.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Sections/MovieSceneSpawnSection.h"
#include "Sections/MovieScene3DAttachSection.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "MovieSceneBinding.h"

#include "NamingTokens/TakeRecorderNamingTokensContext.h"
#include "Recorder/TakeRecorderSubsystem.h"
#include "Containers/Ticker.h"
#include "ITakeRecorderSourcesModule.h"
#include "TakeRecorderSourcesModule.h"
#include "TakeRecorderSourceHelpers.h"
#include "TakeRecorderTimeProcessing.h"
#include "Compilation/MovieSceneCompiledDataManager.h"

#if WITH_EDITOR
#include "AnimationRecorder.h"
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "SequencerUtilities.h"
#include "ILevelSequenceEditorToolkit.h"
#include "ISequencer.h"
#include "LevelEditorSequencerIntegration.h"
#endif // WITH_EDITOR

#include UE_INLINE_GENERATED_CPP_BY_NAME(TakeRecorderActorSource)

DEFINE_LOG_CATEGORY(ActorSerialization);

#define LOCTEXT_NAMESPACE "UTakeRecorderActorSource"
static const FName MovieSceneSectionRecorderFactoryName("MovieSceneTrackRecorderFactory");
static const FName SequencerTrackClassMetadataName("SequencerTrackClass");
static const FName DoNotRecordTag("DoNotRecord");

static TAutoConsoleVariable<bool> CVarTakeRecorderAllowPossessablePIEObjects(
	TEXT("TakeRecorder.AllowPossessablePIEObjects"),
	0,
	TEXT("0: Don't allow recording PIE objects as possessable\n1: Override to allow recording PIE Objects as possessable (note the bindings will be broken!)"),
	ECVF_Default);

namespace UE::TakeRecorderActorSource::Private
{
#if WITH_EDITOR

static AActor* TryLocateBoundActorByGuid(UAssetEditorSubsystem* AssetEditorSubsystem, const ULevelSequence* SequenceToSkip, const ULevelSequence* RootSequenceToSkip, const FGuid& BindingGuid)
{
	for (ULevelSequence* OpenSequence : TObjectRange<ULevelSequence>())
	{
		if (!OpenSequence || OpenSequence == SequenceToSkip || OpenSequence == RootSequenceToSkip)
		{
			continue;
		}
		IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(OpenSequence, false);
		if (const ILevelSequenceEditorToolkit* Toolkit = static_cast<ILevelSequenceEditorToolkit*>(EditorInstance))
		{
			if (const TSharedPtr<ISequencer> FoundSequencer = Toolkit->GetSequencer())
			{
				for (TWeakObjectPtr<> WeakObj : FoundSequencer->FindBoundObjects(BindingGuid, MovieSceneSequenceID::Root))
				{
					if (AActor* BoundActor = Cast<AActor>(WeakObj.Get()))
					{
						return BoundActor;
					}
				}
			}
		}
	}
	return nullptr;
}

static AActor* TryLocateBoundActorBySpawnableLabel(UAssetEditorSubsystem* AssetEditorSubsystem, const ULevelSequence* SequenceToSkip, const ULevelSequence* RootSequenceToSkip, const FString& ActorLabel)
{
	for (ULevelSequence* OpenSequence : TObjectRange<ULevelSequence>())
	{
		if (!OpenSequence || OpenSequence == SequenceToSkip || OpenSequence == RootSequenceToSkip)
		{
			continue;
		}
		IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(OpenSequence, false);
		if (const ILevelSequenceEditorToolkit* Toolkit = static_cast<ILevelSequenceEditorToolkit*>(EditorInstance))
		{
			if (const TSharedPtr<ISequencer> FoundSequencer = Toolkit->GetSequencer())
			{
				UMovieScene* MovieScene = OpenSequence->GetMovieScene();
				for (int32 Idx = 0; Idx < MovieScene->GetSpawnableCount(); ++Idx)
				{
					const FMovieSceneSpawnable& Spawnable = MovieScene->GetSpawnable(Idx);
					if (Spawnable.GetName() != ActorLabel)
					{
						continue;
					}
					for (TWeakObjectPtr<> WeakObj : FoundSequencer->FindBoundObjects(Spawnable.GetGuid(), MovieSceneSequenceID::Root))
					{
						if (AActor* BoundActor = Cast<AActor>(WeakObj.Get()))
						{
							return BoundActor;
						}
					}
				}
			}
		}
	}
	return nullptr;
}

static AActor* TryLocateBoundActorByWorldLabel(const FString& ActorLabel)
{
	if (const UWorld* World = GEditor->GetEditorWorldContext().World())
	{
		for (TActorIterator<AActor> ActorIt(World); ActorIt; ++ActorIt)
		{
			if (ActorIt->GetActorLabel() == ActorLabel)
			{
				return *ActorIt;
			}
		}
	}
	return nullptr;
}

static AActor* TryLocateBoundActorInSequencerAndWorld(const ULevelSequence* SequenceToSkip, const ULevelSequence* RootSequenceToSkip, const FGuid& BindingGuid, const FString& ActorLabel)
{
	UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (BindingGuid.IsValid())
	{
		if (AActor* Found = TryLocateBoundActorByGuid(AssetEditorSubsystem, SequenceToSkip, RootSequenceToSkip, BindingGuid))
		{
			return Found;
		}
	}

	if (AActor* Found = TryLocateBoundActorBySpawnableLabel(AssetEditorSubsystem, SequenceToSkip, RootSequenceToSkip, ActorLabel))
	{
		return Found;
	}

	return TryLocateBoundActorByWorldLabel(ActorLabel);
}

bool IsActorSpawnedInActiveSequence(AActor* InActor)
{
	UTakeRecorderSubsystem* TRSubsystem = GEngine->GetEngineSubsystem<UTakeRecorderSubsystem>();
	ULevelSequence* PendingSequence = TRSubsystem ? TRSubsystem->GetLevelSequence() : nullptr;
	if (!PendingSequence || !PendingSequence->GetMovieScene() || !GEditor)
	{
		return false;
	}

	UE::TakesCore::FActorSequenceInformation ActorInfo(PendingSequence, InActor);
	return ActorInfo.IsSpawnable();
}

TSharedPtr<ISequencer> FindSequencerForRootSequence(const ULevelSequence* RootSequence)
{
	for (const TWeakPtr<ISequencer>& Weak : FLevelEditorSequencerIntegration::Get().GetSequencers())
	{
		TSharedPtr<ISequencer> Pinned = Weak.Pin();
		if (Pinned.IsValid() && Pinned->GetRootMovieSceneSequence() == RootSequence)
		{
			return Pinned;
		}
	}
	return nullptr;
}

/*
 * This may get called frequently and from a UI callback, so the child may already be attached to ExpectedParent
 * in the level by the time we get here. If we leave that attachment in place, the sequencer's
 * pre-animated state capture records "attached to ExpectedParent" as the restore value when our attach
 * track first evaluates - turning the track into a no-op (scrubbing out of range or deleting it
 * won't detach, because the restore state matches the animated state).
 *
 * Detach with KeepWorldTransform so nothing moves visibly - the attach track's first evaluation
 * then re-attaches the child as authored, with "detached" correctly captured as pre-animated state.
 *
 * Returns if the detach was successful.
 */
bool DetachChildPreservingWorldTransform(AActor* InChild, AActor* ExpectedParent)
{
	USceneComponent* ChildRoot = InChild->GetRootComponent();
	if (!ChildRoot)
	{
		return false;
	}

	USceneComponent* CurrentAttachParent = ChildRoot->GetAttachParent();
	if (!CurrentAttachParent)
	{
		// If we didn't find a parent, this is only a success if the expected parent is also null
		return ExpectedParent == nullptr;
	}

	// Guard against unexpected state: the child should currently be attached to ExpectedParent,
	// since that's the attachment we're being asked to mirror into the sequence.
	if (CurrentAttachParent->GetOwner() != ExpectedParent)
	{
		return false;
	}
	ChildRoot->DetachFromComponent(FDetachmentTransformRules::KeepWorldTransform);
	return true;
}

bool HasExistingAttachSectionBinding(const UE::TakesCore::FActorSequenceInformation& ChildInfo)
{
	// As we expect parent to be a spawnable, both of these must exist in the sequence for an attach track to exist.
	if (!ChildInfo.IsControlledBySequence())
	{
		return false;
	}

	// If ChildInfo is controlled, it must have a controlling sequence.
	check(ChildInfo.GetControllingSequence().IsValid());
	UMovieScene* ControllingMovieScene = ChildInfo.GetControllingSequence()->GetMovieScene();
	for (UMovieSceneTrack* ExistingTrack : ControllingMovieScene->FindTracks(UMovieScene3DAttachTrack::StaticClass(), ChildInfo.GetCachedObjectBindingGuid()))
	{
		if (!ExistingTrack)
		{
			continue;
		}

		for (UMovieSceneSection* ExistingSection : ExistingTrack->GetAllSections())
		{
			if (UMovieScene3DAttachSection* ExistingAttachSection = Cast<UMovieScene3DAttachSection>(ExistingSection);
				ExistingAttachSection != nullptr && ExistingAttachSection->GetConstraintBindingID().GetGuid().IsValid())
			{
				// we consider any existing binding to be valid, and we should not recreate another attachment if there is already an active one.
				// We will let the Sequencer take care of that.
				return true;
			}
		}
	}
	return false;
}

FGuid ResolveOrCreateRootBinding(TSharedPtr<ISequencer> Sequencer, ULevelSequence* RootSequence,
	const UE::TakesCore::FActorSequenceInformation& ActorInfo)
{
	if (ActorInfo.IsControlledBySequence())
	{
		return ActorInfo.GetCachedObjectBindingGuid();
	}

	AActor* TargetActor = ActorInfo.GetTargetActor();
	if (!TargetActor)
	{
		return FGuid();
	}

	UMovieScene* RootMovieScene = RootSequence->GetMovieScene();
	if (!RootMovieScene)
	{
		return FGuid();
	}

	UE::Sequencer::FCreateBindingParams Params;
	Params.bSetupDefaults = false;
	Params.BindingNameOverride = TargetActor->GetActorLabel();
	const FGuid NewGuid = FSequencerUtilities::CreateOrReplaceBinding(Sequencer, RootSequence, TargetActor, Params);
	if (!NewGuid.IsValid())
	{
		return FGuid();
	}

	return NewGuid;
}

void DefaultTransformSectionToRelativeTransform(UMovieScene3DTransformSection& Section, FFrameNumber StartFrame, FFrameNumber EndFrame, const FTransform& RelativeTransform)
{
	const FVector Translation = RelativeTransform.GetTranslation();
	const FVector EulerRotation = RelativeTransform.GetRotation().Rotator().Euler();
	const FVector Scale = RelativeTransform.GetScale3D();

	TArrayView<FMovieSceneDoubleChannel*> DoubleChannels = Section.GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>();
	if (DoubleChannels.Num() < 9)
	{
		return;
	}

	Section.Modify();

	DoubleChannels[0]->SetDefault(Translation.X);
	DoubleChannels[1]->SetDefault(Translation.Y);
	DoubleChannels[2]->SetDefault(Translation.Z);

	DoubleChannels[3]->SetDefault(EulerRotation.X);
	DoubleChannels[4]->SetDefault(EulerRotation.Y);
	DoubleChannels[5]->SetDefault(EulerRotation.Z);

	DoubleChannels[6]->SetDefault(Scale.X);
	DoubleChannels[7]->SetDefault(Scale.Y);
	DoubleChannels[8]->SetDefault(Scale.Z);
}

bool TryAuthorAttachTrackWithConstraint(UMovieScene* MovieScene, const FGuid& ChildGuid, const FGuid& ParentGuid,
	FMovieSceneSequenceID ParentSequenceID, FName SocketName, FName ComponentName,
	UTakeRecorderActorSource* AuthoringSource)
{
	if (!MovieScene)
	{
		return false;
	}

	MovieScene->Modify();
	UMovieScene3DAttachTrack* AttachTrack = Cast<UMovieScene3DAttachTrack>(
		MovieScene->AddTrack(UMovieScene3DAttachTrack::StaticClass(), ChildGuid));
	if (!AttachTrack)
	{
		return false;
	}
	AttachTrack->Modify();

	const TRange<FFrameNumber> PlaybackRange = MovieScene->GetPlaybackRange();
	const FFrameNumber StartFrame = UE::MovieScene::DiscreteInclusiveLower(PlaybackRange);
	const int32 Duration = UE::MovieScene::DiscreteSize(PlaybackRange);
	const FFrameNumber EndFrame = StartFrame + FFrameNumber(Duration);
	const TRange<FFrameNumber> AttachRange(StartFrame, EndFrame);

	UE::MovieScene::FRelativeObjectBindingID BindingID(ParentGuid, ParentSequenceID);
	UMovieSceneSection* NewSection = AttachTrack->AddConstraint(StartFrame, Duration, SocketName, ComponentName, BindingID);

	if (!NewSection)
	{
		return false;
	}
	NewSection->SetRange(TRange<FFrameNumber>::All());

	Cast<UMovieScene3DAttachSection>(AttachTrack->GetAllSections().Top())->bFullRevertOnDetach = true;

	// RestoreState completion mode + decoration on the attach section. Setting it explicitly
	// avoids depending on the project default, which determines whether the child returns to
	// its pre-track world position when scrubbing past the attach section's range.
	if (UMovieScene3DAttachSection* AttachSection = Cast<UMovieScene3DAttachSection>(NewSection))
	{
		AttachSection->Modify();
		AttachSection->EvalOptions.EnableAndSetCompletionMode(EMovieSceneCompletionMode::RestoreState);
	}

	return true;
}

/**
 * Author the default transform track that was added for a new attach track.
 * This function assumes that the transform track that we will find was added through a new binding and is not an existing
 * transform track.
 */
bool TryAuthorTransformTrack(UMovieScene* MovieScene, const FGuid& BindingGuid,
	const FTransform& ChildRelativeTransform, UTakeRecorderActorSource* AuthoringSource)
{
	if (!MovieScene)
	{
		return false;
	}

	MovieScene->Modify();

	const TRange<FFrameNumber> PlaybackRange = MovieScene->GetPlaybackRange();
	const FFrameNumber StartFrame = UE::MovieScene::DiscreteInclusiveLower(PlaybackRange);
	const FFrameNumber EndFrame = UE::MovieScene::DiscreteExclusiveUpper(PlaybackRange);

	TArray<UMovieSceneTrack*> FoundTracks = MovieScene->FindTracks(UMovieScene3DTransformTrack::StaticClass(), BindingGuid);

	UMovieScene3DTransformTrack* TransformTrack = !FoundTracks.IsEmpty()
		? Cast<UMovieScene3DTransformTrack>(FoundTracks.Top())
		: nullptr;

	if (TransformTrack)
	{
		// We need to check if there are are any sections with keys - if there are, we do not want to replace information to avoid data loss.
		if (TakesUtils::DoesTrackHaveAnyKeys(*TransformTrack))
		{
			return false;
		}
	}
	else
	{
		TransformTrack = MovieScene->AddTrack<UMovieScene3DTransformTrack>(BindingGuid);
	}

	if (!TransformTrack)
	{
		return false;
	}

	// Remove any and all existing data. We will build a new section.
	TransformTrack->RemoveAllAnimationData();

	UMovieScene3DTransformSection* TransformSection = Cast<UMovieScene3DTransformSection>(TransformTrack->CreateNewSection());

	if (!TransformSection)
	{
		return false;
	}

	TransformSection->Modify();
	TransformSection->SetRange(TRange<FFrameNumber>::All());
	DefaultTransformSectionToRelativeTransform(*TransformSection, StartFrame, EndFrame, ChildRelativeTransform);
	TransformSection->EvalOptions.EnableAndSetCompletionMode(EMovieSceneCompletionMode::RestoreState);

	TransformTrack->UMovieSceneTrack::AddSection(*TransformSection);

	return true;
}

bool AddAttachTrackInActiveSequence(AActor* InChild, AActor* InParent, UTakeRecorderActorSource* InAuthoringSource, FName SocketName = NAME_None, FName ComponentName = NAME_None)
{
	if (!InChild || !InParent || !GEngine)
	{
		return false;
	}

	UTakeRecorderSubsystem* TakeRecorder = GEngine->GetEngineSubsystem<UTakeRecorderSubsystem>();
	ULevelSequence* RootSequence = TakeRecorder ? TakeRecorder->GetLevelSequence() : nullptr;
	UMovieScene* MovieScene = RootSequence ? RootSequence->GetMovieScene() : nullptr;
	if (!MovieScene || MovieScene->IsReadOnly())
	{
		return false;
	}

	TSharedPtr<ISequencer> Sequencer = FindSequencerForRootSequence(RootSequence);
	if (!Sequencer.IsValid())
	{
		return false;
	}

	const UE::TakesCore::FActorSequenceInformation ChildInfo(RootSequence, InChild);
	const UE::TakesCore::FActorSequenceInformation ParentInfo(RootSequence, InParent);

	if (HasExistingAttachSectionBinding(ChildInfo))
	{
		return true;
	}

	/*
	 * Capture the child's relative-to-parent transform NOW, while the child is still attached.
	 * We need this to seed the editor's default-track creation in TryAuthorTransformTrack. Captured before the detach so the relative reflects
	 * the actual offset to the parent, not the post-detach value (where the child has no parent and relative == world).
	 */
	FTransform PreDetachCapturedChildRelativeTransform = FTransform::Identity;
	if (USceneComponent* ChildRoot = InChild->GetRootComponent())
	{
		PreDetachCapturedChildRelativeTransform = ChildRoot->GetRelativeTransform();
	}

	{
		// Defer signed-object change broadcasts across all our mutations, then force-flush on scope
		// exit so the sequencer picks up the new binding + attach track before we notify it below.
		UE::MovieScene::FScopedSignedObjectModifyDefer Defer(/*bInForceFlush=*/true);

		RootSequence->Modify();

		// Detach before the bindings have captured their defaults if we are already attached. Detach with KeepWorldTransform
		// so the child stays put visibly; the attach section's first evaluation re-attaches it.
		// Pre-animated transform state for the attach gets cached at first eval - because the
		// child is detached at that moment with world == relative == W, the cached pre-track
		// value is W. RestoreState + KeepWorld attach rules then restore the child to W when
		// scrubbing past the attach section.
		if (!DetachChildPreservingWorldTransform(InChild, InParent))
		{
			return false;
		}

		// Create bindings after detach so the editor's default-track creation
		// captures the correct world value into the transform section's channels.
		// This prevents any movement.
		const FGuid ChildGuid = ResolveOrCreateRootBinding(Sequencer, RootSequence, ChildInfo);
		const FGuid ParentGuid = ResolveOrCreateRootBinding(Sequencer, RootSequence, ParentInfo);
		if (!ChildGuid.IsValid() || !ParentGuid.IsValid())
		{
			return false;
		}

		if (!TryAuthorAttachTrackWithConstraint(MovieScene, ChildGuid, ParentGuid,
			ParentInfo.GetControllingSequenceID(), SocketName, ComponentName, InAuthoringSource))
		{
			return false;
		}

		// Key the transform track
		if (!TryAuthorTransformTrack(MovieScene, ChildGuid, PreDetachCapturedChildRelativeTransform, InAuthoringSource))
		{
			return false;
		}
	} // Defer flushes here, ensuring compiled data sees our changes before the refresh below.

	Sequencer->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::RefreshAllImmediately);
	return true;
}

#endif // WITH_EDITOR

// Defined with the auto attach helpers it relies on.
static void SortByAttachDepth(TArray<TWeakObjectPtr<UActorComponent>>& InOutComponents);

/** Starts InRecorder, created after the take started, recording into InMovieScene from the frame of InCurrentSequenceTime. */
static void StartRecorderMidTake(UMovieSceneTrackRecorder& InRecorder, const UMovieScene& InMovieScene, const FQualifiedFrameTime& InCurrentSequenceTime)
{
	// cbb: This should match the logic in TakeRecorderSources if changed.
	const FFrameNumber FirstFrameOfSequence = InCurrentSequenceTime.ConvertTo(InMovieScene.GetTickResolution()).FloorToFrame();
	InRecorder.SetSectionStartTimecode(FApp::GetTimecode(), FirstFrameOfSequence);
}

} // namespace UE::TakeRecorderActorSource::Private

UTakeRecorderSource* UTakeRecorderActorSource::AddSourceForActor(AActor* InActor, UTakeRecorderSources* InSources)
{
	if (InSources == nullptr)
	{
		FFrame::KismetExecutionMessage(TEXT("The Source is invalid."), ELogVerbosity::Error);
		return nullptr;
	}
	
	if (InActor == nullptr)
	{
		FFrame::KismetExecutionMessage(TEXT("The Actor is invalid."), ELogVerbosity::Error);
		return nullptr;
	}

	if (!TakeRecorderSourcesUtils::IsActorRecordable(InActor))
	{
		FFrame::KismetExecutionMessage(*FString::Printf(TEXT("The Actor: %s is not recordable."), *InActor->GetPathName()), ELogVerbosity::Error);
		return nullptr;
	}

	if (UTakeRecorderSource* ExistingSource = TakeRecorderSourceHelpers::FindMatchingSourceForActor(InSources, InActor))
	{
		return ExistingSource;
	}

	UTakeRecorderActorSource* NewSource = InSources->AddSource<UTakeRecorderActorSource>();
	NewSource->SetSourceActor(InActor);
	return NewSource;
}

void UTakeRecorderActorSource::RemoveActorFromSources(AActor* InActor, UTakeRecorderSources* InSources)
{
	if (InSources == nullptr)
	{
		FFrame::KismetExecutionMessage(TEXT("The Source to remove from is invalid."), ELogVerbosity::Error);
		return;
	}

	if (InActor == nullptr)
	{
		FFrame::KismetExecutionMessage(TEXT("The Actor to remove is invalid."), ELogVerbosity::Error);
		return;
	}

	if (UTakeRecorderSource* ExistingSource = TakeRecorderSourceHelpers::FindMatchingSourceForActor(InSources, InActor))
	{
		InSources->RemoveSource(ExistingSource);
	}
}

namespace TakeRecorderActorSource
{
static bool bAllowsSpawnableObjects = true;
}

bool UTakeRecorderActorSource::AllowsSpawnableObjects() { return TakeRecorderActorSource::bAllowsSpawnableObjects; }
void UTakeRecorderActorSource::SetAllowsSpawnableObjects(bool bInAllowsSpawnableObjects) { TakeRecorderActorSource::bAllowsSpawnableObjects  = bInAllowsSpawnableObjects; }

UTakeRecorderActorSource::UTakeRecorderActorSource(const FObjectInitializer& ObjInit)
	: Super(ObjInit)
{
	RecordType = ETakeRecorderActorRecordType::ProjectDefault;
	bReduceKeys = true;
	AttachRecordBehaviour = ETakeRecorderAttachRecordBehaviour::ProjectDefault;
	bShowProgressDialog = true;

	TargetSequenceID = MovieSceneSequenceID::Invalid;

	// Build the property map on initialization so that sources created at runtime have a default map
	RebuildRecordedPropertyMap();
}

bool UTakeRecorderActorSource::TickRecovery(float /*DeltaTime*/)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::TickRecovery);
#if WITH_EDITOR
	if (!Target.IsLoaded() && !CachedActorLabel.IsEmpty() && bTargetIsSequencerActor)
	{
		TryRecoverTarget();
	}
#endif
	return true;
}

void UTakeRecorderActorSource::ForEachNewAllowedUnrecordedActor(const TSet<AActor*>& InActors, TFunctionRef<void(AActor*)> InVisitor) const
{
	AActor* TargetPtr = Target.Get();

	TSet<AActor*> ActorsWithEnabledSources;
	TSet<AActor*> ActorsWithDisabledSources;
	GatherAllActorsBeingRecorded(ActorsWithEnabledSources, ActorsWithDisabledSources);

	for (AActor* NewRefActor : InActors)
	{
		if (!::IsValid(NewRefActor) || !TakeRecorderSourcesUtils::IsActorRecordable(NewRefActor) || NewRefActor == TargetPtr || ActorsWithEnabledSources.Contains(NewRefActor))
		{
			continue;
		}

		if (ActorsWithDisabledSources.Contains(NewRefActor))
		{
			UE_LOGF(LogTakesCore, Warning, "Disregarding automatically adding %ls as a recording source because it has been explicitly disabled.", *NewRefActor->GetName());
			continue;
		}

		InVisitor(NewRefActor);
	}
}

void UTakeRecorderActorSource::GatherAllActorsBeingRecorded(TSet<AActor*>& OutActorsWithEnabledSources, TSet<AActor*>& OutActorsWithDisabledSources) const
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::GatherAllActorsBeingRecorded);
	UTakeRecorderSources* SourcesList = GetTypedOuter<UTakeRecorderSources>();
	if (!SourcesList)
	{
		// Soft return - no outer UTakeRecorderSources just means there can be no enabled or disabled sources.
		return;
	}

	for (UTakeRecorderSource* Source : SourcesList->GetSources())
	{
		if (UTakeRecorderActorSource* ActorSource = Cast<UTakeRecorderActorSource>(Source))
		{
			AActor* TargetActor = ActorSource->Target.Get();
			if (TargetActor)
			{
				if (ActorSource->bEnabled)
				{
					OutActorsWithEnabledSources.Add(TargetActor);
				}
				else
				{
					OutActorsWithDisabledSources.Add(TargetActor);
				}
			}
		}
	}
}

USceneComponent* UTakeRecorderActorSource::GetTargetAttachParent() const
{
	USceneComponent* RootComponent = Target.IsLoaded() ? Target->GetRootComponent() : nullptr;
	USceneComponent* AttachParent = RootComponent ? RootComponent->GetAttachParent() : nullptr;
	return ::IsValid(AttachParent) ? AttachParent : nullptr;
}

void UTakeRecorderActorSource::GatherAttachmentParentHierarchy(USceneComponent* InFromComponent, TSet<AActor*>& OutAttachedParentActors) const
{
	if (ResolveAttachRecordBehaviour() != ETakeRecorderAttachRecordBehaviour::Hierarchy || InFromComponent == nullptr)
	{
		return;
	}

	USceneComponent* TargetRootComponent = Target.IsLoaded() ? Target->GetRootComponent() : nullptr;
	if (!TargetRootComponent)
	{
		return;
	}

	USceneComponent* CurrentComponent = InFromComponent;
	if (CurrentComponent == TargetRootComponent)
	{
		// Protect against trying to record self again, and step up to the parent if the provided component is the target's root component.
		CurrentComponent = TargetRootComponent->GetAttachParent();
	}

	TSet<USceneComponent*> VisitedComponents;

	while (CurrentComponent)
	{
		bool bIsAlreadyVisited = false;
		VisitedComponents.Add(CurrentComponent, &bIsAlreadyVisited);
		if (bIsAlreadyVisited)
		{
			break;
		}

		USceneComponent* OwnerRootComponent = nullptr;
		if (AActor* Owner = CurrentComponent->GetOwner())
		{
			OutAttachedParentActors.Add(Owner);
			OwnerRootComponent = Owner->GetRootComponent();
		}
		// We can skip forward to the root component for that Actor as it'll end up adding all of its children
		// which will include the component we may be attached to.
		CurrentComponent = OwnerRootComponent ? OwnerRootComponent->GetAttachParent() : nullptr;
	}
}

void UTakeRecorderActorSource::TickParentHierarchyReferences(const FQualifiedFrameTime& CurrentSequenceTime)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::TickParentHierarchyReferences);
	if (ResolveAttachRecordBehaviour() != ETakeRecorderAttachRecordBehaviour::Hierarchy)
	{
		return;
	}

	USceneComponent* AttachParentThisTick = GetTargetAttachParent();

	if (AttachParentThisTick == RecordingAttachParentLastTick.Get())
	{
		return;
	}

	RecordingAttachParentLastTick = AttachParentThisTick;

	TSet<AActor*> ParentActorsThisTick;
	GatherAttachmentParentHierarchy(AttachParentThisTick, ParentActorsThisTick);
	StartRecordingParentActors(ParentActorsThisTick, CurrentSequenceTime);
}

void UTakeRecorderActorSource::TickComponentAttachments(TConstArrayView<TObjectPtr<USceneComponent>> InComponentsAttachedToAnotherActor, const FQualifiedFrameTime& CurrentSequenceTime)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::TickComponentAttachments);

	// Nothing can be recorded for these attachments in None mode, and the mode cannot change during a take.
	if (InComponentsAttachedToAnotherActor.IsEmpty() || ResolveAttachRecordBehaviour() == ETakeRecorderAttachRecordBehaviour::None)
	{
		RecordingComponentAttachParentsLastTick.Reset();
		return;
	}

	TMap<TWeakObjectPtr<USceneComponent>, TWeakObjectPtr<USceneComponent>> AttachParentsThisTick = MoveTemp(ScratchComponentAttachParents);
	TSet<AActor*> ParentActorsThisTick;
	FMovieScene3DAttachTrackRecorderFactory AttachFactory;

	for (USceneComponent* SceneComponent : InComponentsAttachedToAnotherActor)
	{
		// A CanRecord delegate for a component added this tick may have destroyed or reattached this one since it was collected.
		if (!::IsValid(SceneComponent) || !TakesUtils::IsAttachParentOwnedByAnotherActor(*SceneComponent))
		{
			continue;
		}

		USceneComponent* AttachParent = SceneComponent->GetAttachParent();
		AttachParentsThisTick.Add(SceneComponent, AttachParent);

		const TWeakObjectPtr<USceneComponent>* AttachParentLastTick = RecordingComponentAttachParentsLastTick.Find(SceneComponent);
		if (AttachParentLastTick && AttachParentLastTick->Get() == AttachParent)
		{
			continue;
		}

		// Parents are only needed to bind an attach section to, so none are recorded for a component whose attachment is not recorded.
		if (!AttachFactory.CanRecordObject(SceneComponent) || !EnsureComponentAttachRecorder(*SceneComponent, CurrentSequenceTime))
		{
			continue;
		}

		GatherAttachmentParentHierarchy(AttachParent, ParentActorsThisTick);
	}

	StartRecordingParentActors(ParentActorsThisTick, CurrentSequenceTime);

	ScratchComponentAttachParents = MoveTemp(RecordingComponentAttachParentsLastTick);
	ScratchComponentAttachParents.Reset();
	RecordingComponentAttachParentsLastTick = MoveTemp(AttachParentsThisTick);
}

bool UTakeRecorderActorSource::EnsureComponentAttachRecorder(USceneComponent& InComponent, const FQualifiedFrameTime& CurrentSequenceTime)
{
	FMovieScene3DAttachTrackRecorderFactory AttachFactory;
	if (!AttachFactory.CanCreateTrackRecorderForHost(this, Target.Get()))
	{
		return false;
	}

	FGuid ComponentGuid;
	for (const UMovieSceneTrackRecorder* TrackRecorder : TrackRecorders)
	{
		if (TrackRecorder && TrackRecorder->GetSourceObject() == &InComponent)
		{
			if (TrackRecorder->IsA<UMovieScene3DAttachTrackRecorder>())
			{
				return true;
			}
			ComponentGuid = TrackRecorder->GetObjectGuid();
		}
	}

	if (!ComponentGuid.IsValid() || !IsComponentAttachTrackEnabled(InComponent))
	{
		return false;
	}

	UMovieSceneTrackRecorder* AttachRecorder = AttachFactory.CreateTrackRecorderForObject();
	if (!AttachRecorder)
	{
		return false;
	}

	UE_LOGF(LogTakesCore, Log, "Component %ls on Actor %ls attached to another Actor, beginning to record its attachment now.", *InComponent.GetReadableName(), *GetNameSafe(Target.Get()));

	TrackRecorders.Add(AttachRecorder);
	UMovieScene* MovieScene = TargetLevelSequence->GetMovieScene();
	AttachRecorder->CreateTrack(this, &InComponent, MovieScene, GetSettingsObjectForFactory(AttachFactory.GetSettingsClass()), ComponentGuid);
	UE::TakeRecorderActorSource::Private::StartRecorderMidTake(*AttachRecorder, *MovieScene, CurrentSequenceTime);
	return true;
}

bool UTakeRecorderActorSource::DoesSpawnableTemplateDetachFromOtherActors() const
{
	return !GetRecordToPossessable();
}

bool UTakeRecorderActorSource::HasComponentAttachTrackRecorder(const USceneComponent& InComponent) const
{
	return TrackRecorders.ContainsByPredicate([&InComponent](const UMovieSceneTrackRecorder* InTrackRecorder)
		{
			return InTrackRecorder && InTrackRecorder->GetSourceObject() == &InComponent && InTrackRecorder->IsA<UMovieScene3DAttachTrackRecorder>();
		});
}

bool UTakeRecorderActorSource::IsComponentAttachTrackEnabled(USceneComponent& InComponent)
{
	const UActorRecorderPropertyMap* PropertyMap = GetPropertyMapForComponentRecursive(&InComponent, RecordedProperties);
	if (!PropertyMap)
	{
		return true;
	}

	const FString AttachRecorderName = FMovieScene3DAttachTrackRecorderFactory().GetDisplayName().ToString();
	return !PropertyMap->Properties.ContainsByPredicate([&AttachRecorderName](const FActorRecordedProperty& InProperty)
		{
			return !InProperty.bEnabled && InProperty.RecorderName.ToString() == AttachRecorderName;
		});
}

void UTakeRecorderActorSource::StartRecordingParentActors(const TSet<AActor*>& InParentActors, const FQualifiedFrameTime& CurrentSequenceTime)
{
	if (InParentActors.IsEmpty())
	{
		return;
	}

	UTakeRecorderSources* Sources = GetTypedOuter<UTakeRecorderSources>();
	if (!::IsValid(Sources))
	{
		return;
	}

	// We want to call UTakeRecorderSources::AddSource to ensure the new source is correctly created and registered, but we do not want to call StartRecording
	// during the construction iteration. This is to avoid PreRecording being triggered and recursive sources being created for grandparents that we then recreate again here.
	TArray<UTakeRecorderSource*> NewSources;
	ForEachNewAllowedUnrecordedActor(InParentActors, [this, Sources, &NewSources](AActor* InActor)
	{
		UE::TakesCore::FActorSequenceInformation NewActorSequenceInfo(RootLevelSequence, InActor);
		if (NewActorSequenceInfo.IsControlledBySequence())
		{
			return;
		}

		// This is called from within the tick, which is iterating the sources. We are able to add a new source here as this is iterated by index and we add onto the end, therefore preventing
		// any iterator invalidation. This matches the behavior of UTakeRecorderCameraCutSource but should be noted if the iteration logic were to change.
		UTakeRecorderActorSource* ActorSource = Sources->AddSource<UTakeRecorderActorSource>();
		if (!ActorSource)
		{
			return;
		}
		// Setting the source actor through the function ensures internal property maps are also updated.
		ActorSource->SetSourceActor(InActor);
		ActorSource->ParentSource = this;
		ActorSource->RecordType = RecordType;

		NewSources.Add(ActorSource);
		// Add to our complete list so they correctly get removed on post recording.
		AddedActorSources.Add(ActorSource);
	});

	if (!NewSources.IsEmpty())
	{
		Sources->StartRecordingSource(NewSources, CurrentSequenceTime);
	}
}

void UTakeRecorderActorSource::TryRecoverTarget(const ULevelSequence* InSequenceToSkip, const ULevelSequence* InRootSequenceToSkip)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::TryRecoverTarget);
#if WITH_EDITOR
	if (CachedActorLabel.IsEmpty() || !GEditor)
	{
		return;
	}

	if (AActor* RecoveredActor = UE::TakeRecorderActorSource::Private::TryLocateBoundActorInSequencerAndWorld(
		InSequenceToSkip, InRootSequenceToSkip, CachedObjectBindingGuid, CachedActorLabel))
	{
		Target = RecoveredActor;
		if (UTakeRecorderActorSource* Original = WeakOriginalSource.Get())
		{
			Original->Target = RecoveredActor;
		}
	}
#endif
}

void UTakeRecorderActorSource::Initialize()
{
#if WITH_EDITOR
	if (!HasAnyFlags(RF_ClassDefaultObject) && GEngine)
	{
		GEngine->OnLevelActorAttached().AddUObject(this, &UTakeRecorderActorSource::HandleActorAttached);
		GEngine->OnLevelActorDetached().AddUObject(this, &UTakeRecorderActorSource::HandleActorDetached);
	}
#endif // WITH_EDITOR
}

bool UTakeRecorderActorSource::IsValid() const
{
	return (Target.IsLoaded());
}

TArray<UTakeRecorderSource*> UTakeRecorderActorSource::PreRecording(ULevelSequence* InSequence, FMovieSceneSequenceID InSequenceID, ULevelSequence* InRootSequence, FManifestSerializer* InManifestSerializer)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::PreRecording);
	// Don't bother doing anything if we don't have a valid actor to record.
	if (!Target.IsLoaded())
	{
		// Only attempt target recovery for Sequencer-managed spawnables.
		if (CachedActorLabel.IsEmpty() || !bTargetIsSequencerActor)
		{
			return TArray<UTakeRecorderSource*>();
		}

		TryRecoverTarget(InSequence, InRootSequence);

		if (Target.IsLoaded())
		{
			UE_LOGF(LogTakesCore, Warning, "Take Recorder: Actor source target '%ls' was invalid (likely a Sequencer spawnable replaced when the recording sequence was opened). Recovered successfully.", *CachedActorLabel);
		}
		else
		{
			UE_LOGF(LogTakesCore, Warning, "Take Recorder: Actor source target '%ls' was invalid and could not be recovered. This source will be skipped.", *CachedActorLabel);
			return TArray<UTakeRecorderSource*>();
		}
	}
	// We used to do this at the PostRecording but other Actor sources may need to check you recorded an animation so we keep it around
	TrackRecorders.Empty();

	// Resolve which actor we wish to record 
	AActor* ActorToRecord = Target.Get();
	TargetLevelSequence = InSequence;
	// Resolved once so the record type stays fixed for the whole take. The query iterates all loaded classes, which is too costly per tick.
	bTargetLevelSequenceAllowsSpawnableObjects = TargetLevelSequence && TargetLevelSequence->AllowsSpawnableObjects();
	RootLevelSequence = InRootSequence;
	TargetSequenceID = InSequenceID;

	if (ResolveAttachRecordBehaviour() != ETakeRecorderAttachRecordBehaviour::None)
	{
		// Ensure our sequence is compiled so that we can find any potential parent bindings that exist.
		if (UMovieSceneCompiledDataManager* CompiledDataManager = UMovieSceneCompiledDataManager::GetPrecompiledData())
		{
			// This will take a fast exit if it is already compiled and not dirty.
			CompiledDataManager->Compile(InRootSequence);
		}
	}

	// Resolve which movie scene our data should go into
	UMovieScene* MovieScene = TargetLevelSequence->GetMovieScene();

	FString ObjectBindingName = ActorToRecord->GetName();

	UE::TakesCore::FActorSequenceInformation SequenceInfo(RootLevelSequence, ActorToRecord);
	bTargetIsSequencerActor = SequenceInfo.IsControlledBySequence();

	// Look to see if the movie scene already has our object binding in it (which is common if we're recording a new take) so we can
	// replace the data that was already there...
	CachedObjectBindingGuid = SequenceInfo.GetCachedObjectBindingGuid();

	// Fallback as a last attempt to find binding guid if not found and we are trying to overwrite a spawnable.
	if (!CachedObjectBindingGuid.IsValid() && !GetRecordToPossessable() && ResolveSpawnableOverwriteBehaviour() == ETakeRecorderSpawnableOverwriteBehavior::OverwriteLegacy)
	{
	#if WITH_EDITOR
		const FString ActorLabel = ActorToRecord->GetActorLabel();
	#else
		const FString ActorLabel = ActorToRecord->GetName();
	#endif
		for (int32 i = 0; i < MovieScene->GetPossessableCount(); ++i)
		{
			const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(i);
			if (Possessable.GetName() == ActorLabel)
			{
				CachedObjectBindingGuid = Possessable.GetGuid();
				break;
			}
		}
	}

	bool bReuseExistingBinding = CheckIfBindingCanBeReused(SequenceInfo);

	// Rengenerate the binding if this is a spawnable or recording into subsequences.
	bool bRegenerateBindingGuid = SequenceInfo.IsSpawnable();

	if (UTakeRecorderSources* Sources = GetTypedOuter<UTakeRecorderSources>();
		Sources != nullptr && Sources->GetSettings().bRecordSourcesIntoSubSequences)
	{
		bRegenerateBindingGuid = true;
		bReuseExistingBinding = false;
	}

	// Recording operates on a DuplicateObject copy of each source; the Take Recorder panel
	// shows the original. Store a weak pointer to the original now so FinalizeRecording can
	// update its Target after recording ends. The original is identified by matching
	// CachedActorLabel and living in a different level sequence than the recording copy
	// (TargetLevelSequence). We cannot use Target validity as a filter because the per-tick
	// recovery check may have already restored the original's Target before PreRecording runs.
	if (bTargetIsSequencerActor)
	{
		for (UTakeRecorderActorSource* OtherSource : TObjectRange<UTakeRecorderActorSource>())
		{
			if (OtherSource != this &&
				OtherSource->CachedActorLabel == CachedActorLabel &&
				OtherSource->GetTypedOuter<ULevelSequence>() != TargetLevelSequence)
			{
				WeakOriginalSource = OtherSource;
				break;
			}
		}
		// Also update the original immediately so the panel shows the correct actor
		// during the window between initialization and when recording starts.
		if (UTakeRecorderActorSource* Original = WeakOriginalSource.Get())
		{
			Original->Target = ActorToRecord;
			Original->CachedObjectBindingGuid = CachedObjectBindingGuid;
		}
	}
	// Don't clear existing data if we're recording into an existing take as a spawnable. We want the original object, and its recorded data,
	// to persist throughout this new recording. Sequencer actors also need to have their data preserved.
	if (!bTargetIsSequencerActor && OverwriteExistingTrackData())
	{
		CleanExistingDataFromSequence(CachedObjectBindingGuid, *TargetLevelSequence);
		// CleanExistingDataFromSequence removed the binding that CachedObjectBindingGuid referred to.
		// Reset it so the possessable/spawnable paths below always create a fresh binding rather than
		// treating a stale (now-removed) possessable GUID as valid.
		CachedObjectBindingGuid.Invalidate();
	}
	
	// Initialize the header for this actor in the Manifest Serializer for streaming data capture.
#if WITH_EDITOR
	const FString ActorId = ActorToRecord->GetActorLabel();
#else // WITH_EDITOR
	const FString ActorId = ActorToRecord->GetName();
#endif // WITH_EDITOR

	FName SerializedType("Actor");
	FActorFileHeader Header(ObjectBindingName, ActorId, SerializedType, ActorToRecord->GetClass()->GetPathName(), false);

	if (GetRecordToPossessable())
	{
		// If a user adds a PIE-only instance as a recordable object, they can't record this to a possessable (because the binding will be broken when they exit PIE).
		if (!CVarTakeRecorderAllowPossessablePIEObjects->GetBool() &&
			Target->GetWorld()->WorldType != EWorldType::Editor 
		#if WITH_EDITOR
			&& GEditor && !GEditor->ObjectsThatExistInEditorWorld.Get(Target.Get())
		#endif // WITH_EDITOR
			)
		{
			UE_LOGF(LogTakesCore, Warning, "Attempted to record an actor that does not exist in the editor world to a possessable. Forcing recording of %ls as a Spawnable so that the resulting binding is not broken!", *Target->GetName());
			RecordType = ETakeRecorderActorRecordType::Spawnable;
		}
		else
		{
			// Create a Possessable object binding in the Sequence and then bind it to our actor
			if (!bTargetIsSequencerActor || bRegenerateBindingGuid)
			{
			#if WITH_EDITOR
				const FString ActorID = ActorToRecord->GetActorLabel();
			#else // WITH_EDITOR
				const FString ActorID = ActorToRecord->GetName();
			#endif // WITH_EDITOR
				CachedObjectBindingGuid = MovieScene->AddPossessable(ActorID, ActorToRecord->GetClass());
				check(CachedObjectBindingGuid.IsValid());
				TargetLevelSequence->BindPossessableObject(CachedObjectBindingGuid, *ActorToRecord, ActorToRecord->GetWorld());
			}
			else
			{
				// The binding already exists in the recording sequence, inherited from the source sequence
				// via duplication, or owned by Sequencer for spawnable actors.
				ULevelSequence* TemplateSequence = InRootSequence ? InRootSequence : InSequence;
				CachedObjectTemplate = Cast<AActor>(MovieSceneHelpers::GetObjectTemplate(TemplateSequence, CachedObjectBindingGuid, MovieSceneHelpers::CreateTransientSharedPlaybackState(ActorToRecord, TemplateSequence)));
			}

			Header.bRecordToPossessable = true;
		}
	}
	
	if (!GetRecordToPossessable())
	{
		// We need to store the object template in the Movie Scene (because it's a complex UObject)
		// instead of trying to place this data into the non-UObject safe data stream.
		// Note: Sequencer-managed actors (bTargetIsSequencerActor) are handled via the possessable path
		// above, with their inherited spawnable GUID already resolved before we reach this block.

		if (SequenceInfo.IsSpawnable())
		{
			if (TStrongObjectPtr<UMovieSceneSequence> StrongControllingSequence = SequenceInfo.GetControllingSequence().Pin())
			{
				// Grab the object template before we do any kind of binding replacement to ensure we have a valid template for spawnables.
				CachedObjectTemplate = Cast<AActor>(MovieSceneHelpers::GetObjectTemplate(StrongControllingSequence.Get(), CachedObjectBindingGuid, MovieSceneHelpers::CreateTransientSharedPlaybackState(ActorToRecord, StrongControllingSequence.Get())));
			}
		}

		// Always create or replace binding when not dealing with a spawnable actor.
		if (!SequenceInfo.IsSpawnable() || !CachedObjectBindingGuid.IsValid() || bRegenerateBindingGuid)
		{
		#if WITH_EDITOR
			UE::Sequencer::FCreateBindingParams CreateBindingParams;
			CreateBindingParams.bSpawnable = true;
			CreateBindingParams.bAllowCustomBinding = true;
			CreateBindingParams.BindingNameOverride = ActorToRecord->GetActorLabel();
			CachedObjectBindingGuid = FSequencerUtilities::CreateOrReplaceBinding(nullptr, InSequence, ActorToRecord, CreateBindingParams);
		#else // WITH_EDITOR
			CachedObjectBindingGuid = MovieSceneHelpers::TryCreateCustomSpawnableBinding(InSequence, ActorToRecord);
		#endif // WITH_EDITOR

			// SetupDefaults (called inside CreateOrReplaceBinding) adds a spawn track so the
			// actor is immediately spawned when the recording sequence is evaluated by the
			// open Sequencer. This produces a duplicate instance alongside the original level
			// actor. Remove the spawn track now (before Sequencer's RefreshTree evaluates it).
			// We re-add it in FinalizeRecording so the saved take plays back correctly.
			if (UMovieScene* RecordingMovieScene = InSequence->GetMovieScene())
			{
				if (UMovieSceneTrack* SpawnTrack = RecordingMovieScene->FindTrack(
					UMovieSceneSpawnTrack::StaticClass(), CachedObjectBindingGuid))
				{
					RecordingMovieScene->RemoveTrack(*SpawnTrack);
					bRemovedSpawnTrack = true;
				}
			}
		}

		if (!CachedObjectTemplate.IsValid())
		{
			// Try again to grab the template for anything we missed.
			CachedObjectTemplate = Cast<AActor>(MovieSceneHelpers::GetObjectTemplate(InSequence, CachedObjectBindingGuid, MovieSceneHelpers::CreateTransientSharedPlaybackState(ActorToRecord, InSequence)));
		}
		
		if (CachedObjectTemplate.IsValid())
		{
			Header.TemplateName = CachedObjectTemplate->GetName();
			PostProcessCreatedObjectTemplateImpl(CachedObjectTemplate.Get());
		}
		else
		{
			UE_LOGF(LogTakesCore, Warning, "Take Recorder: No spawnable template could be found for actor '%ls', so its dynamically added components cannot be recorded.", *GetNameSafe(ActorToRecord));
		}
	}

	Header.Guid = CachedObjectBindingGuid;
	if (InManifestSerializer)
	{
		FManifestProperty  ManifestProperty(ObjectBindingName, FName("Actor"), CachedObjectBindingGuid);
		InManifestSerializer->WriteFrameData(InManifestSerializer->FramesWritten, ManifestProperty);
	
		FString AssetPath = InManifestSerializer->GetLocalCaptureDir();  

		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
		if (!PlatformFile.DirectoryExists(*AssetPath))
		{
			PlatformFile.CreateDirectory(*AssetPath);
		}

		AssetPath = AssetPath / ObjectBindingName;
		if (!PlatformFile.DirectoryExists(*AssetPath))
		{
			PlatformFile.CreateDirectory(*AssetPath);
		}

		ActorSerializer.SetLocalCaptureDir(AssetPath);

		FText Error;

		FString FileName = FString::Printf(TEXT("%s_%s"), *SerializedType.ToString(), *ObjectBindingName);

		if (!ActorSerializer.OpenForWrite(FileName, Header, Error))
		{
			//UE_LOGF(LogFrameTransport, Error, "Cannot open frame debugger cache %ls. Failed to create archive.", *InFilename);
			UE_LOGF(ActorSerialization, Warning, "Error Opening Actor Sequencer File: Subject '%ls' Error '%ls'", *ObjectBindingName, *Error.ToString());
		}

	}

	// Now we need to create the section recorders for each of the enabled properties based on the property map.
	// Any components spawned at runtime will get picked up on Tick and have section recorders created for them mid-recording.
	// For Sequencer-managed actors in preserve mode, skip section recorder creation only when the binding already
	// has existing tracks in the recording sequence. If there are no tracks yet, we still need to record them.
	// When bReuseExistingBinding is set, we must still run section recorders to capture the take into the reused binding.
	bool bSkipSectionRecorders = false;
	if (bTargetIsSequencerActor && !OverwriteExistingTrackData() && !bReuseExistingBinding)
	{
		const UMovieScene* RecordingMovieScene = TargetLevelSequence ? TargetLevelSequence->GetMovieScene() : nullptr;
		const FMovieSceneBinding* ExistingBinding = RecordingMovieScene ? RecordingMovieScene->FindBinding(CachedObjectBindingGuid) : nullptr;

		// if the existing binding is null, check in the originating controlling sequence from the Sequence Information
		if (ExistingBinding == nullptr)
		{
			if (TStrongObjectPtr<UMovieSceneSequence> StrongControllingSequence = SequenceInfo.GetControllingSequence().Pin())
			{
				RecordingMovieScene = StrongControllingSequence->GetMovieScene();
				ExistingBinding = RecordingMovieScene ? RecordingMovieScene->FindBinding(CachedObjectBindingGuid) : nullptr;
			}
		}

		bSkipSectionRecorders = ExistingBinding && ExistingBinding->GetTracks().Num() > 0;
	}

	// Update our cached list of components so that we don't detect them all as new components on the first Tick.
	// Skipped components are logged here and in TickRecording, but only once per take each because they are tracked in ReportedSkippedComponents.
	ReportedSkippedComponents.Reset();
	const bool bUpdateReferencedActorList = false;
	const bool bLogSkippedComponents = true;
	CollectAllComponents(CachedComponentList, bUpdateReferencedActorList, bLogSkippedComponents);

	// Assign the attach parent now before we start ticking so we can detect any early frame changes.
	RecordingAttachParentLastTick = GetTargetAttachParent();

	// Left empty so that the first tick checks every component attached to another actor, catching any that attached after its recorders were chosen.
	RecordingComponentAttachParentsLastTick.Reset();

	// Walk our parent chain until we get to the root and make sure all of our parent actors are recorded. This allows our transforms
	// to always be in local space (conversion to world space can be done in Sequencer via baking transforms) and attach tracks
	EnsureParentHierarchyIsReferenced(TargetLevelSequence);

	// Create any new Actor Sources for Actors that we reference (either parents or attached components that belong to other actors)
	CreateNewActorSourceForReferencedActors();

	if (!bSkipSectionRecorders)
	{
		TArray<UObject*> TraversedObjects;
		CreateSectionRecordersRecursive(ActorToRecord, RecordedProperties, TraversedObjects);
	}

	// We might have generated new Actors to be recorded so that the current actor can be recorded.
	// We may have added our parents (so that transforms work) or we might have added an actor who
	// has a component that is currently attached to us.
	return AddedActorSources;
}

void UTakeRecorderActorSource::OnAllSourcesPreRecordingFinished()
{
	DoCreatePendingTrackRecorders();
}

void UTakeRecorderActorSource::EnsureParentHierarchyIsReferenced()
{
	EnsureParentHierarchyIsReferenced(TargetLevelSequence);
}

void UTakeRecorderActorSource::EnsureParentHierarchyIsReferenced(ULevelSequence* InLevelSequence)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::EnsureParentHierarchyIsReferenced);
	if (ResolveAttachRecordBehaviour() != ETakeRecorderAttachRecordBehaviour::Hierarchy || InLevelSequence == nullptr)
	{
		return;
	}

	// We need to start with our parent so that we don't try to add another recording for ourself
	// as we're already in the process of creating a recording for ourself!
	USceneComponent* CurrentComponent = GetTargetAttachParent();
	GatherAttachmentParentHierarchy(CurrentComponent, NewReferencedActors);

	// Components attached to another actor's component bind their attach tracks to that actor in the same way, where their attachment is recorded.
	// The attach factory rejects the target's root, whose attachment is recorded by the target's own attach track and handled above.
	FMovieScene3DAttachTrackRecorderFactory AttachFactory;
	for (const TWeakObjectPtr<UActorComponent>& WeakComponent : CachedComponentList)
	{
		USceneComponent* SceneComponent = Cast<USceneComponent>(WeakComponent.Get());
		if (SceneComponent
			&& TakesUtils::IsAttachParentOwnedByAnotherActor(*SceneComponent)
			&& AttachFactory.CanRecordObject(SceneComponent)
			&& IsComponentAttachTrackEnabled(*SceneComponent))
		{
			GatherAttachmentParentHierarchy(SceneComponent->GetAttachParent(), NewReferencedActors);
		}
	}
}

void UTakeRecorderActorSource::StartRecording(const FTimecode& InSectionStartTimecode, const FFrameNumber& InSectionFirstFrame, class ULevelSequence* InSequence)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::StartRecording);
	// Now that every source has had PreRecording called on it and we're about to start recording, iterate through each one and set
	// their starts to the most up to date time sample.
	for (UMovieSceneTrackRecorder* Recorder : TrackRecorders)
	{
		if (!Recorder)
		{
			UE_LOGF(LogTakesCore, Error, "Start Recording: Actor source %ls has an invalid recorder.", *Target.GetAssetName());
			continue;
		}
		// The Frame Number is the sequence time we should record into, but we want to get
		// a Timecode stamp that reflects the real time it was recorded... This kind of conflicts
		// with 
		Recorder->SetSectionStartTimecode(InSectionStartTimecode, InSectionFirstFrame);
	}
}

void UTakeRecorderActorSource::CreateSectionRecordersRecursive(UObject* ObjectToRecord, UActorRecorderPropertyMap* PropertyMap, TArray<UObject*>& TraversedObjects)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::CreateSectionRecordersRecursive);
	if (TraversedObjects.Contains(ObjectToRecord))
	{
		return;
	}

	TraversedObjects.Add(ObjectToRecord);
	
	// We asked external modules whether this object can be recorded when we generated PropertyMap. They might have changed their mind,
	// e.g. if CanRecord depends on some dynamic state of the object, which the user has toggled since the last call.
	using namespace UE::TakeRecorderSources;
	if (!FTakeRecorderSourcesModule::Get().CanRecord(FCanRecordArgs(ObjectToRecord)))
	{
		return;
	}

	FGuid Guid = CachedObjectBindingGuid;
	if (ObjectToRecord->IsA<UActorComponent>())
	{
		UActorComponent* Component = Cast<UActorComponent>(ObjectToRecord);
		// Components are duplicated into the Object Template that belongs inside of the owning Movie Scene.
		// A Spawnable Object Binding is created tied to it to re-create the actor itself, but to record
		// properties about components on that object we create Possessable Object Bindings instead and bind the 
		// Possessable to the object inside the template that gets spawned.

		
		// This can be called even on Possessables (and is encouraged to do so as it does a sanity check and a warning if a dynamically added component is put on a Possessable)
		// This will update the Object Template with the given component if it does not already have a component with the same relative path.
		UActorComponent* NewlyDuplicatedComponent = nullptr;
		bool bNewComponentAdded = EnsureObjectTemplateHasComponent(Component, NewlyDuplicatedComponent);

		UActorComponent* ComponentToRecord = bNewComponentAdded ? NewlyDuplicatedComponent : Component;

		// Possessables are named after the template component, which for a duplicate is not the recorded component's name.
		UMovieScene* MovieScene = TargetLevelSequence->GetMovieScene();
		Guid = FGuid();
		for (int32 PossessableCount = 0; PossessableCount < MovieScene->GetPossessableCount(); ++PossessableCount)
		{
			const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(PossessableCount);
			if (Possessable.GetParent() == CachedObjectBindingGuid && Possessable.GetName() == ComponentToRecord->GetName()
			#if WITH_EDITOR
				&& Possessable.GetPossessedObjectClass() == ComponentToRecord->GetClass()
			#endif // WITH_EDITOR
				)
			{
				Guid = Possessable.GetGuid();
				break;
			}
		}

		// cbb: Not sure what this is accomplishing
		if (!Guid.IsValid())
		{
			Guid = MovieScene->AddPossessable(ComponentToRecord->GetName(), ComponentToRecord->GetClass());
		}

		// Set up parent/child guids for possessables within spawnables
		FMovieScenePossessable* ChildPossessable = MovieScene->FindPossessable(Guid);
		if (ensure(ChildPossessable))
		{
			ChildPossessable->SetParent(CachedObjectBindingGuid, MovieScene);
		}

		// Bindings are stored relative to their context outer. Newly duplicated components have a different outer
		TargetLevelSequence->BindPossessableObject(Guid, *ComponentToRecord, bNewComponentAdded ? CachedObjectTemplate.Get() : Target.Get());

		FActorProperty  ActorCompFrame(ComponentToRecord->GetName(), FName("Component"), Guid);
		ActorCompFrame.Type = EActoryPropertyType::ComponentType;
		ActorCompFrame.BindingName = Target.Get()->GetName();
		ActorCompFrame.ClassName = ComponentToRecord->GetClass()->GetName();
		ActorSerializer.WriteFrameData(ActorSerializer.FramesWritten, ActorCompFrame);
	}

	auto AddSectionRecorder = [this, ObjectToRecord, Guid](UMovieSceneTrackRecorder* SectionRecorder,
		const TSubclassOf<UMovieSceneTrackRecorderSettings>& SettingsClass)
		{
			TrackRecorders.Add(SectionRecorder);
			
			FCreateTrackArgs CreateTrackArgs
			{
				SectionRecorder,
				ObjectToRecord,
				GetSettingsObjectForFactory(SettingsClass),
				Guid
			};
			PendingTrackRecorders.Add(MoveTemp(CreateTrackArgs));
		};
	
	// We need to iterate through the Property Map to see if the user wants to record this property or not
	// We store the name of the Factory that can do the recording in the Property Map so for now we shortcut
	// and just look up Factories by name instead of replicating all of the logic that goes into initializing
	// the property map.
	for (FActorRecordedProperty& Property : PropertyMap->Properties)
	{
		// Skip any properties that the user doesn't want to record
		if (!Property.bEnabled)
		{
			continue;
		}

		TArray<IMovieSceneTrackRecorderFactory*> ModularFactories = IModularFeatures::Get().GetModularFeatureImplementations<IMovieSceneTrackRecorderFactory>(MovieSceneSectionRecorderFactoryName);
		TArray<IMovieSceneTrackRecorderFactory*> PropertyInstanceFactories;
		bool bFoundRecorder = false;
		for (IMovieSceneTrackRecorderFactory* Factory : ModularFactories)
		{
			// Check this is the right factory for the property, and that it can be created with the current settings.
			// cbb: Can't FText == FText?
			if (Factory->GetDisplayName().ToString() == Property.RecorderName.ToString() && Factory->CanCreateTrackRecorderForHost(this, Target.Get()))
			{
				if (UMovieSceneTrackRecorder* SectionRecorder = Factory->CreateTrackRecorderForObject())
				{
					if (Factory->IsSerializable())
					{
						AActor* ActorToRecord = Target.Get();
						FString Name =  ObjectToRecord->GetName();
						FActorProperty  ActorFrame(Name, Factory->GetSerializedType(), Guid);
						ActorSerializer.WriteFrameData(ActorSerializer.FramesWritten, ActorFrame);
						SectionRecorder->SetSavedRecordingDirectory(ActorSerializer.GetLocalCaptureDir());
					}
					
					AddSectionRecorder(SectionRecorder, Factory->GetSettingsClass());

					bFoundRecorder = true;
					break;
				}
			}
			
			if (Factory->CanHandlePropertyInstance())
			{
				PropertyInstanceFactories.Add(Factory);
			}
		}

		if (!bFoundRecorder)
		{
			// Our current fallback property recorder isn't registered in the modular factories list so that it always goes last.
			TArray<FString> PropertyNames;
			Property.PropertyName.ToString().ParseIntoArray(PropertyNames, TEXT("."));

			FProperty* PropertyInstance = nullptr;
			UStruct* SearchStruct = ObjectToRecord->GetClass();
			for (auto PropertyStringName : PropertyNames)
			{
				PropertyInstance = SearchStruct ? SearchStruct->FindPropertyByName(FName(*PropertyStringName)) : nullptr;
				SearchStruct = nullptr;
				if (PropertyInstance)
				{
					if (FStructProperty* AsStructProperty = CastField<FStructProperty>(PropertyInstance))
					{
						SearchStruct = AsStructProperty->Struct;
					}
				}
				if (!PropertyInstance) break;
			}

			if (PropertyInstance)
			{
				auto CreateTrackRecorderForProperty = [&](const IMovieSceneTrackRecorderFactory& TrackRecorderFactory)
				{
					if (UMovieSceneTrackRecorder* SectionRecorder = TrackRecorderFactory.CreateTrackRecorderForProperty(ObjectToRecord, Property.PropertyName))
					{
						if (TrackRecorderFactory.IsSerializable())
						{
							AActor* ActorToRecord = Target.Get();
							FString Name =  ObjectToRecord->GetName();
							FActorProperty  ActorFrame(Name, TrackRecorderFactory.GetSerializedType(), Guid);
							ActorFrame.Type = EActoryPropertyType::PropertyType;
							ActorFrame.PropertyName = Property.PropertyName.ToString();
							ActorSerializer.WriteFrameData(ActorSerializer.FramesWritten, ActorFrame);
							SectionRecorder->SetSavedRecordingDirectory(ActorSerializer.GetLocalCaptureDir());
						}
						
						AddSectionRecorder(SectionRecorder, TrackRecorderFactory.GetSettingsClass());
					}
				};
				
				auto FindPropertyInstanceFactoryLambda = [ObjectToRecord, PropertyInstance](const IMovieSceneTrackRecorderFactory* Factory)
				{
					return Factory->CanRecordProperty(ObjectToRecord, PropertyInstance);
				};
				
				// First check if there's a dedicated recorder to handle a property instance.
				if (IMovieSceneTrackRecorderFactory** PropertyInstanceFactoryPtr = PropertyInstanceFactories.FindByPredicate(FindPropertyInstanceFactoryLambda))
				{
					IMovieSceneTrackRecorderFactory* PropertyInstanceFactory = *PropertyInstanceFactoryPtr;
					check(PropertyInstanceFactory->CanHandlePropertyInstance());
					CreateTrackRecorderForProperty(*PropertyInstanceFactory);
				}
				else
				{
					// Fall back to the generic property recorder factory.
					FMovieScenePropertyTrackRecorderFactory TrackRecorderFactory;
					if (TrackRecorderFactory.CanRecordProperty(ObjectToRecord, PropertyInstance))
					{
						CreateTrackRecorderForProperty(TrackRecorderFactory);
					}
				}
			}
			else 
			{
				UE_LOGF(LogTakesCore, Warning, "Unable to find property %ls. Cannot record.", *ObjectToRecord->GetName()); 
			}
		}
	}

	// Now iterate through any children and repeat.
	for (UActorRecorderPropertyMap* Child : PropertyMap->Children)
	{
		UObject* ChildObject = Child->RecordedObject.Get();
		if (ChildObject)
		{
			CreateSectionRecordersRecursive(ChildObject, Child, TraversedObjects);
		}
		else
		{
			UE_LOGF(LogTakesCore, Warning, "Attempted to resolve soft object path %ls but failed, skipping entire child hierarchy for recording. This is likely because the object only exists at edit time. Ideally we would filter out these and not create entries in the Property Map, but they may want to record editor-only objects at edit time.", 
				*Child->RecordedObject.ToString());
		}
	}
}

void UTakeRecorderActorSource::TickRecording(const FQualifiedFrameTime& CurrentSequenceTime)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::TickRecording);
	// Resumed before the component comparison below, which relies on the components cached for a replaced target.
	if (bResumePending)
	{
		bResumePending = false;
		ResumeTrackRecorders(CurrentSequenceTime);
	}

	// Each frame we want to compare against the list of components we were recording last frame. 
	// This will allow us to detect newly added components and components that were removed at runtime,
	// which allows us to properly update their resulting spawn track.
	// Reuses the allocation from the cached list of the previous frame; the two are swapped at the end of the tick.
	TSet<TWeakObjectPtr<UActorComponent>> CurrentComponentList = MoveTemp(ScratchComponentList);
	CurrentComponentList.Reset();
	const bool bUpdateReferencedActorList = false;
	const bool bLogSkippedComponents = true;
	// Reuses the allocation of the previous frame, returned at the end of the tick.
	TArray<TObjectPtr<USceneComponent>> ComponentsAttachedToAnotherActor = MoveTemp(ScratchComponentsAttachedToAnotherActor);
	ComponentsAttachedToAnotherActor.Reset();
	CollectAllComponents(CurrentComponentList, bUpdateReferencedActorList, bLogSkippedComponents, &ComponentsAttachedToAnotherActor);

	TArray<TWeakObjectPtr<UActorComponent>> NewComponentsAdded;
	TArray<TWeakObjectPtr<UActorComponent>> NewComponentsRemoved;

	for (TWeakObjectPtr<UActorComponent> CurrentComponent : CurrentComponentList)
	{
		// Track any components added to our list this frame
		if (CurrentComponent.IsValid() && !CachedComponentList.Contains(CurrentComponent))
		{
			NewComponentsAdded.Add(CurrentComponent);
		}
	}

	for (TWeakObjectPtr<UActorComponent> OldComponent : CachedComponentList)
	{
		// Now do the reverse and mark any components that have been removed.
		if (OldComponent.IsValid() && !CurrentComponentList.Contains(OldComponent))
		{
			NewComponentsRemoved.Add(OldComponent);
		}
	}

	// A component and its attach or auto attach parent can appear in the same frame, in either order. Parents go first so that the child
	// finds both the parent's property map and its duplicate on the Object Template.
	UE::TakeRecorderActorSource::Private::SortByAttachDepth(NewComponentsAdded);

	TArray<UObject*> TraversedObjects;
	for (TWeakObjectPtr<UActorComponent> AddedComponent : NewComponentsAdded)
	{
		if (Target.IsLoaded() && AddedComponent.IsValid())
		{
			UE_LOGF(LogTakesCore, Log, "Detected newly added component %ls on Actor %ls, beginning to record component's properties now.", *AddedComponent->GetReadableName(), *Target->GetName());
			TSet<UMovieSceneTrackRecorder*> PreviousTrackRecorders = TSet<UMovieSceneTrackRecorder*>(TrackRecorders);

			// We should create a new property map attached to the right parent, and then initialize it using existing flow. This works for Possessables too as it will throw a warning that
			// the binding will be broken.
			UActorRecorderPropertyMap* ComponentPropertyMap = NewObject<UActorRecorderPropertyMap>(this, MakeUniqueObjectName(this, UActorRecorderPropertyMap::StaticClass(), AddedComponent->GetFName()), RF_Transactional);
			ComponentPropertyMap->RecordedObject = AddedComponent.Get();

			// Add the new property map as a child of the correct parent, otherwise recursion doesn't work when we try to update the cached number of recorded properties.
			UActorRecorderPropertyMap* ParentPropertyMap = GetParentPropertyMapForComponent(AddedComponent.Get());
			if (ParentPropertyMap)
			{
				ParentPropertyMap->Children.Add(ComponentPropertyMap);
			}
			else
			{
				UE_LOGF(LogTakesCore, Log, "A component %ls was added to actor %ls at runtime but we couldn't find the property map for the parent. Is the parent no longer valid?", *AddedComponent->GetName(), *Target->GetName());
			}

			// Create the Property Map
			RebuildRecordedPropertyMapRecursive(AddedComponent.Get(), ComponentPropertyMap);

			// Create the Section Recorders required
			CreateSectionRecordersRecursive(AddedComponent.Get(), ComponentPropertyMap, TraversedObjects);

			// Ensure our track recorders are fully created after creating the initial sections.
			DoCreatePendingTrackRecorders();
			
			// Update our numbers on the display
			UpdateCachedNumberOfRecordedProperties();

			// We need to call StartRecording on only the Track Recorders created in this situation.
			for (UMovieSceneTrackRecorder* TrackRecorder : TrackRecorders)
			{
				// If the track recorder existed before we added this component then it has already had StartRecording called on it.
				if (!TrackRecorder || PreviousTrackRecorders.Contains(TrackRecorder))
				{
					continue;
				}
				
				UE::TakeRecorderActorSource::Private::StartRecorderMidTake(*TrackRecorder, *TargetLevelSequence->GetMovieScene(), CurrentSequenceTime);
			}
		}
	}

	for (TWeakObjectPtr<UActorComponent> RemovedComponent : NewComponentsRemoved)
	{
		if (Target.IsLoaded() && RemovedComponent.IsValid())
		{
			UE_LOGF(LogTakesCore, Log, "Detected removed component %ls on Actor %ls, stopping recording of component's properties now.", *RemovedComponent->GetReadableName(), *Target->GetName());
			// sequencer-todo: notify the spawn track that no more data is needed for this without actually removing the object from the template/cdo
		}

		// Remove this component from the duplicate map so that if it gets re-added later (with the same name) it will not get duplicated again.
		for (auto It = DuplicateComponentMap.CreateIterator(); It; ++It)
		{
			if (It.Value() == RemovedComponent)
			{
				It.RemoveCurrent();
				break;
			}
		}
	}

	// Process any attachment changes, and start recording any new attach parents.
	TickParentHierarchyReferences(CurrentSequenceTime);
	TickComponentAttachments(ComponentsAttachedToAnotherActor, CurrentSequenceTime);

	// Now that we've initialized any new components and sources, we can tick all of our recordings to get the last frame's data.
	for (UMovieSceneTrackRecorder* Recorder : TrackRecorders)
	{
		if (Recorder)
		{
			Recorder->RecordSample(CurrentSequenceTime);
		}
	}

	// Update our cached list, keeping last frame's allocation for reuse.
	ScratchComponentList = MoveTemp(CachedComponentList);
	CachedComponentList = MoveTemp(CurrentComponentList);

	ComponentsAttachedToAnotherActor.Reset();
	ScratchComponentsAttachedToAnotherActor = MoveTemp(ComponentsAttachedToAnotherActor);
}

void UTakeRecorderActorSource::StopRecording(ULevelSequence* InSequence)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::StopRecording);
	for (UMovieSceneTrackRecorder* TrackRecorder : TrackRecorders)
	{
		if (!TrackRecorder)
		{
			UE_LOGF(LogTakesCore, Error, "Stop Recording: Actor source %ls has an invalid recorder.", *Target.GetAssetName());
			continue;
		}
		TrackRecorder->StopRecording();
	}
	
	ActorSerializer.Close();
}

namespace UE::TakeRecorderActorSource::Private
{
TOptional<TRange<FFrameNumber>> GetFrameRange(UMovieScene* MovieScene, FMovieSceneBinding* Binding)
{
	TOptional<TRange<FFrameNumber>> FrameRange;
	check(Binding);

	// In case we need it later, get the earliest timecode source *before* we
	// add the take section, since its timecode source will be default
	// constructed as all zeros and might accidentally compare as earliest.
	const FMovieSceneTimecodeSource EarliestTimecodeSource = MovieScene->GetEarliestTimecodeSource();

	for (UMovieSceneTrack* Track : Binding->GetTracks())
	{
		for (UMovieSceneSection* Section : Track->GetAllSections())
		{
			if (Section->HasStartFrame() && Section->HasEndFrame())
			{
				if (!FrameRange.IsSet())
				{
					FrameRange = Section->GetRange();
				}
				else
				{
					FrameRange = TRange<FFrameNumber>::Hull(FrameRange.GetValue(), Section->GetRange());
				}
			}
		}
	}
	return FrameRange;
}

UMovieSceneTakeTrack* FindOrAddTakeTrack(UMovieScene* MovieScene, const FGuid& CachedObjectBindingGuid)
{
	UMovieSceneTakeTrack* TakeTrack = MovieScene->FindTrack<UMovieSceneTakeTrack>(CachedObjectBindingGuid);
	if (!TakeTrack)
	{
		TakeTrack = MovieScene->AddTrack<UMovieSceneTakeTrack>(CachedObjectBindingGuid);
	}
	return TakeTrack;
}

}
void UTakeRecorderActorSource::ProcessRecordedTimes(ULevelSequence* InSequence)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::ProcessRecordedTimes);
	UMovieScene* MovieScene = InSequence->GetMovieScene();

	FMovieSceneBinding* Binding = MovieScene->FindBinding(CachedObjectBindingGuid);
	if (!Binding)
	{
		return;
	}

	// In case we need it later, get the earliest timecode source *before* we
	// add the take section, since its timecode source will be default
	// constructed as all zeros and might accidentally compare as earliest.
	TOptional<TRange<FFrameNumber>> FrameRange =
		UE::TakeRecorderActorSource::Private::GetFrameRange(MovieScene, Binding);

	// Create a new take track or reuse the existing one based on binding.
	UMovieSceneTakeTrack* TakeTrack = UE::TakeRecorderActorSource::Private::FindOrAddTakeTrack(MovieScene, CachedObjectBindingGuid);

	// Add the recorded times to the take track.
	UE::TakesCore::ProcessRecordedTimes(InSequence, TakeTrack, FrameRange, UTakeRecorderSources::RecordedTimes);
}

UMovieSceneAnimationTrackRecorderEditorSettings* UTakeRecorderActorSource::GetBestTrackRecorderEditorSettings() const
{
	// This is called when the instance settings most likely don't exist, but we should still check them.
	// The animation track recorder editor settings are shared with normal actor (non-animation) usage for asset and track name.
	if (UMovieSceneAnimationTrackRecorderEditorSettings* InstanceSettings
		= Cast<UMovieSceneAnimationTrackRecorderSettings>(GetSettingsObjectForFactory(UMovieSceneAnimationTrackRecorderSettings::StaticClass())))
	{
		return InstanceSettings;
	}
	// Fallback to global.
	return GetMutableDefault<UMovieSceneAnimationTrackRecorderEditorSettings>();
}

void UTakeRecorderActorSource::DoCreatePendingTrackRecorders()
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::DoCreatePendingTrackRecorders);
	for (const FCreateTrackArgs& PendingTrack : PendingTrackRecorders)
	{
		check(PendingTrack.TrackRecorder.IsValid());
		check(PendingTrack.ObjectToRecord.IsValid());
		check(PendingTrack.ObjectGuid.IsValid());
		
		PendingTrack.TrackRecorder->CreateTrack(this, PendingTrack.ObjectToRecord.Get(),
			TargetLevelSequence->GetMovieScene(), PendingTrack.FactorySettings.Get(), PendingTrack.ObjectGuid);
	}
	
	PendingTrackRecorders.Empty();
}

TArray<UTakeRecorderSource*> UTakeRecorderActorSource::PostRecording(ULevelSequence* InSequence, class ULevelSequence* InRootSequence, const bool bCancelled)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::PostRecording);
	FTakeRecorderParameters Parameters;
	Parameters.User = GetDefault<UTakeRecorderUserSettings>()->Settings;
	Parameters.Project = GetDefault<UTakeRecorderProjectSettings>()->Settings;

	FString TargetId;

	if (Target.IsLoaded())
	{
	#if WITH_EDITOR
		TargetId = Target.Get()->GetActorLabel();
	#else // WITH_EDITOR
		TargetId = Target.Get()->GetName();
	#endif // WITH_EDITOR
	}

	FScopedSlowTask SlowTask((float)TrackRecorders.Num() + 1.0f, FText::Format(LOCTEXT("ProcessingActor", "Generating MovieScene Data for Actor {0}"), !TargetId.IsEmpty() ? FText::FromString(TargetId) : FText::GetEmpty()));
	SlowTask.MakeDialog(false, bShowProgressDialog);

	// We need to do some post-processing tasks on the Track Recorders (such as animation motion source fixup) so we do this now before finalizing
	{
		SlowTask.EnterProgressFrame(0.1f, LOCTEXT("PostProcessingTrackRecorder", "Post Processing Track Recorders"));
		PostProcessTrackRecorders(InSequence);
	}

	// Finalize each Section Recorder and allow it to write data into the Level Sequence.
	int32 SectionRecorderIndex = 0;
	for (UMovieSceneTrackRecorder* SectionRecorder : TrackRecorders)
	{
		if (!SectionRecorder)
		{
			UE_LOGF(LogTakesCore, Error, "Post Recording: Actor source %ls has an invalid section recorder.", *Target.GetAssetName());
			continue;
		}
		
		// Increment before entering the progress frame so we get "1/1" instead of "0/1"
		SectionRecorderIndex++;

		// takerecorder-todo: Section Recorders should have display names, update this to use those.
		SlowTask.EnterProgressFrame(1.0f, FText::Format(LOCTEXT("FinalizingTrackRecorder", "Finalizing Section Recorder {0}/{1}"), SectionRecorderIndex, TrackRecorders.Num()));
		if (bCancelled)
		{
			SectionRecorder->CancelTrack();
		}
		else
		{
			SectionRecorder->FinalizeTrack();
		}
	}

	if (!bCancelled)
	{
		if (Parameters.Project.bRecordTimecode)
		{
			ProcessRecordedTimes(InSequence);
		}

		if (Target.IsLoaded() && !ParentSource)
		{
			// Automatically add or update the camera cut track if there is a camera component
			AActor* TargetActor = Target.Get();

			if (TargetActor->GetComponentByClass(UCameraComponent::StaticClass()))
			{
				FGuid RecordedCameraGuid = GetRecordedActorGuid(Target.Get());
				FMovieSceneSequenceID RecordedCameraSequenceID = GetLevelSequenceID(Target.Get());
				TakesUtils::CreateCameraCutTrack(InRootSequence, RecordedCameraGuid, RecordedCameraSequenceID, InRootSequence->GetMovieScene()->GetPlaybackRange());
			}

		#if WITH_EDITOR
			// Swap our target actor to the Editor actor (in case the recording was added while in PIE)
			if (AActor* EditorActor = EditorUtilities::GetEditorWorldCounterpartActor(Target.Get()))
			{
				Target = EditorActor;
			}
		#endif // WITH_EDITOR
		}
	}

	// Force to authority role in case of capturing replicated actors
	if (CachedObjectTemplate.IsValid() && !CachedObjectTemplate->HasAuthority())
	{
		CachedObjectTemplate->SetRole(ROLE_Authority);
	}

	// No longer need to track the Object Template that was created inside the level sequence.
	if (!bTargetIsSequencerActor)
	{
		CachedObjectBindingGuid.Invalidate();
	}
	CachedObjectTemplate = nullptr;
	CachedComponentList.Empty();
	ReportedSkippedComponents.Empty();
	ComponentPathsAtPause.Empty();
	TargetAtPause.Reset();
	bResumePending = false;
	ScratchComponentList.Empty();
	ScratchActorComponents.Empty();
	ScratchComponentsOutsideRootHierarchy.Empty();
	ScratchComponentsAttachedToAnotherActor.Empty();
	ScratchPendingSceneComponents.Empty();
	ScratchComponentAttachParents.Empty();
	DuplicateComponentMap.Empty();

	if (bIsTemporarySource)
	{
		// So this source can be cleaned up later.
		AddedActorSources.Add(this);
	}
	
	// We may have generated some temporary recording sources
	return AddedActorSources;
}

void UTakeRecorderActorSource::FinalizeRecording()
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::FinalizeRecording);
#if WITH_EDITOR

	// For Sequencer-managed actors the recording instance is destroyed when the recording
	// sequence closes. Re-point Target at the new live instance so this source remains
	// usable (e.g. for display in the Take Recorder panel or the next recording).
	// We defer the lookup by a configurable number of ticks so that the source sequence's
	// Sequencer has time to evaluate and respawn the actor before we search for it.
	if (!CachedActorLabel.IsEmpty() && bTargetIsSequencerActor)
	{
		// Number of ticks to wait before resolving the new Target. Increase if the source
		// sequence's Sequencer needs more evaluation cycles to respawn the actor.
		static const int32 RetargetTickDelay = 2;

		// Clear the original's Target so the per-tick recovery check fires on the original.
		// Without this, Target still points at the live recording-time actor and the check's
		// !Target.IsValid() condition is false, leaving the panel pointing at a soon-to-be-
		// destroyed actor rather than triggering a fresh search.
		if (UTakeRecorderActorSource* Original = WeakOriginalSource.Get())
		{
			Original->Target = nullptr;
		}

		TWeakObjectPtr<UTakeRecorderActorSource> WeakThis(this);
		TWeakObjectPtr<UTakeRecorderActorSource> WeakOriginal = WeakOriginalSource;
		FString LabelToFind = CachedActorLabel;
		FGuid GuidToFind = CachedObjectBindingGuid;
		int32 TicksRemaining = RetargetTickDelay;

		FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateLambda([WeakThis, WeakOriginal, LabelToFind, GuidToFind, TicksRemaining](float) mutable -> bool
			{
				if (--TicksRemaining >= 0)
				{
					return true; // Keep ticking until delay has elapsed
				}

				UTakeRecorderActorSource* This = WeakThis.Get();
				if (!This || !GEditor)
				{
					return false;
				}

				AActor* NewTarget = nullptr;

				// Primary: ISequencer binding cache - authoritative once the source sequence
				// has completed at least one evaluation cycle after the recording closed.
				UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
				for (ULevelSequence* OpenSequence : TObjectRange<ULevelSequence>())
				{
					if (!OpenSequence)
					{
						continue;
					}
					IAssetEditorInstance* EditorInstance = AssetEditorSubsystem->FindEditorForAsset(OpenSequence, false);
					if (ILevelSequenceEditorToolkit* LevelSequenceToolkit = static_cast<ILevelSequenceEditorToolkit*>(EditorInstance))
					{
						if (TSharedPtr<ISequencer> FoundSequencer = LevelSequenceToolkit->GetSequencer())
						{
							for (TWeakObjectPtr<> WeakObj : FoundSequencer->FindBoundObjects(GuidToFind, MovieSceneSequenceID::Root))
							{
								if (AActor* BoundActor = Cast<AActor>(WeakObj.Get()))
								{
									NewTarget = BoundActor;
									break;
								}
							}
						}
					}
					if (NewTarget)
					{
						break;
					}
				}

				// Fallback: world label search.
				if (!NewTarget)
				{
					if (UWorld* World = GEditor->GetEditorWorldContext().World())
					{
						for (TActorIterator<AActor> ActorIt(World); ActorIt; ++ActorIt)
						{
							if (ActorIt->GetActorLabel() == LabelToFind)
							{
								NewTarget = *ActorIt;
								break;
							}
						}
					}
				}

				if (NewTarget)
				{
					// Update the copy (this source) and also the original source that the Take
					// Recorder panel is displaying - recording runs on a DuplicateObject copy, so
					// only the original is visible to the user after recording completes.
					// Also cache the GUID on the original so TryRecoverTarget()'s GUID-based
					// path can use it when the per-tick recovery check fires.
					This->Target = NewTarget;
					if (UTakeRecorderActorSource* Original = WeakOriginal.Get())
					{
						Original->Target = NewTarget;
						Original->CachedObjectBindingGuid = GuidToFind;
					}
				}

				return false; // Done - remove this ticker
			})
		);
		WeakOriginalSource = nullptr;
	}

	// Re-add the spawn track that was removed in PreRecording to prevent a duplicate actor
	// during recording. Without it the take would have a spawnable with no spawn track and
	// would never spawn during playback.
	if (bRemovedSpawnTrack && CachedObjectBindingGuid.IsValid() && TargetLevelSequence)
	{
		if (UMovieScene* RecordingMovieScene = TargetLevelSequence->GetMovieScene())
		{
			UMovieSceneSpawnTrack* SpawnTrack = Cast<UMovieSceneSpawnTrack>(
				RecordingMovieScene->FindTrack(UMovieSceneSpawnTrack::StaticClass(), CachedObjectBindingGuid));
			if (!SpawnTrack)
			{
				SpawnTrack = Cast<UMovieSceneSpawnTrack>(
					RecordingMovieScene->AddTrack(UMovieSceneSpawnTrack::StaticClass(), CachedObjectBindingGuid));
			}
			if (SpawnTrack && SpawnTrack->GetAllSections().IsEmpty())
			{
				SpawnTrack->Modify();
				if (UMovieSceneSpawnSection* SpawnSection = Cast<UMovieSceneSpawnSection>(SpawnTrack->CreateNewSection()))
				{
					SpawnSection->GetChannel().SetDefault(true);
					SpawnSection->SetRange(TRange<FFrameNumber>::All());
					SpawnTrack->UMovieSceneTrack::AddSection(*SpawnSection);
					SpawnTrack->SetObjectId(CachedObjectBindingGuid);
				}
			}
		}
		bRemovedSpawnTrack = false;
	}

	CachedObjectBindingGuid.Invalidate();

#endif
	
	// Null these out there and NOT in PostRecording because they are used for cross sequence object binding via GetLevelSequenceID in PostRecording
	TargetLevelSequence = nullptr;
	bTargetLevelSequenceAllowsSpawnableObjects = false;
	RootLevelSequence = nullptr;
	RecordingAttachParentLastTick.Reset();
	RecordingComponentAttachParentsLastTick.Reset();
	AddedActorSources.Reset();

	ParentSource = nullptr;
}

namespace UE::TakeRecorderActorSource::Private
{

FProcessRecordedTimeParams GetTimecodeRecordingParameters()
{
	FString HoursName = GetDefault<UMovieSceneTakeSettings>()->HoursName;
	FString MinutesName = GetDefault<UMovieSceneTakeSettings>()->MinutesName;
	FString SecondsName = GetDefault<UMovieSceneTakeSettings>()->SecondsName;
	FString FramesName = GetDefault<UMovieSceneTakeSettings>()->FramesName;
	FString SubFramesName = GetDefault<UMovieSceneTakeSettings>()->SubFramesName;
	FString RateName = GetDefault<UMovieSceneTakeSettings>()->RateName;
	FString SlateName = GetDefault<UMovieSceneTakeSettings>()->SlateName;

	return FProcessRecordedTimeParams {
		.HoursName = HoursName,
		.MinutesName = MinutesName,
		.SecondsName = SecondsName,
		.FramesName = FramesName,
		.SubFramesName = SubFramesName,
		.RateName = RateName,
		.SlateName = SlateName
	};
}

}
void UTakeRecorderActorSource::PostProcessTrackRecorders(ULevelSequence* InSequence)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::PostProcessTrackRecorders);
	FTakeRecorderParameters Parameters;
	Parameters.User = GetDefault<UTakeRecorderUserSettings>()->Settings;
	Parameters.Project = GetDefault<UTakeRecorderProjectSettings>()->Settings;

	FProcessRecordedTimeParams RecordedTimeParams = UE::TakeRecorderActorSource::Private::GetTimecodeRecordingParameters();
#if WITH_EDITOR
	if (UTakeMetaData* TakeMetaData = InSequence->FindMetaData<UTakeMetaData>())
	{
		RecordedTimeParams.Slate = FString::Printf(TEXT("%s_%d"), *TakeMetaData->GetSlate(), TakeMetaData->GetTakeNumber());
	}
#endif // WITH_EDITOR

	// We want to look at all Animation Track recorders and remove root motion if the transform
	// for that component is being recorded. We copy the animation out of the Animation Track
	// so that we accurately capture the original motion.
	UMovieScene3DTransformTrackRecorder* RootTransformRecorder = nullptr;
	UMovieSceneAnimationTrackRecorder* FirstAnimationRecorder = nullptr;

	for (UMovieSceneTrackRecorder* TrackRecorder : TrackRecorders)
	{
		if (!TrackRecorder)
		{
			UE_LOGF(LogTakesCore, Error, "Post Process Track Recorders: Actor source %ls has an invalid recorder.", *Target.GetAssetName());
			continue;
		}
		AActor* SourceActor = Cast<AActor>(TrackRecorder->GetSourceObject());
		AActor* SourceEditorActor = 
		#if WITH_EDITOR
			SourceActor ? EditorUtilities::GetEditorWorldCounterpartActor(SourceActor) : 
		#endif // WITH_EDITOR
			nullptr;
		AActor* TargetActor = Target.Get();

		if (!RootTransformRecorder && TrackRecorder->IsA<UMovieScene3DTransformTrackRecorder>() && (TargetActor == SourceActor || TargetActor == SourceEditorActor))
		{
			RootTransformRecorder = Cast<UMovieScene3DTransformTrackRecorder>(TrackRecorder);
		}

		// Cache the first animation recorder that has actual recorded animation.
		UMovieSceneAnimationTrackRecorder* AnimationRecorder = Cast<UMovieSceneAnimationTrackRecorder>(TrackRecorder);
		if (!FirstAnimationRecorder && AnimationRecorder && AnimationRecorder->GetAnimSequence())
		{
			FirstAnimationRecorder = AnimationRecorder;
		}

		// Early out once we have both of them.
		if (RootTransformRecorder && FirstAnimationRecorder)
		{
			break;
		}
	}
	// We need to take the root motion data from the animation and override the data the Transform Track had originally captured if we are removing root
	if (RootTransformRecorder && FirstAnimationRecorder && FirstAnimationRecorder->RootWasRemoved())
	{
		RootTransformRecorder->PostProcessAnimationData(FirstAnimationRecorder);
		FirstAnimationRecorder->RemoveRootMotion();
	}

	// Remove root motion on all other animation track recorders
	for (UMovieSceneTrackRecorder* TrackRecorder : TrackRecorders)
	{
		if (!TrackRecorder)
		{
			UE_LOGF(LogTakesCore, Error, "Post Process Track Recorders: Actor source %ls has an invalid recorder.", *Target.GetAssetName());
			continue;
		}
		
		if (TrackRecorder->IsA<UMovieSceneAnimationTrackRecorder>())
		{
			UMovieSceneAnimationTrackRecorder* AnimationTrackRecorder = Cast<UMovieSceneAnimationTrackRecorder>(TrackRecorder);
			
			if (TrackRecorder != FirstAnimationRecorder && AnimationTrackRecorder->RootWasRemoved())
			{
				AnimationTrackRecorder->RemoveRootMotion();
			}
			
			if (Parameters.Project.bRecordTimecode)
			{
				AnimationTrackRecorder->ProcessRecordedTimes(RecordedTimeParams);
			}
		}
	}

	// Reset transform for recorded spawnable actors when their skeletal animation is recorded in world space 
	// but a transform track is not being recorded.
	// 
	// This is a very specific case with the following parameters:
	// 1. Skeletal mesh actor is recorded as a spawnable.
	// 2. Skeletal mesh actor is a child of another actor which is not being recorded (this results in the bones being recorded in world space)
	// 3. Transform track is set to not record.
	//
	// When this occurs, the transform of the spawnable is doubled up because the root bone is in world space
	// and the spawnable template is also in world space.The fix here is to reset the spawnable template's 
	// transform to identity.	
	if (FirstAnimationRecorder && !RootTransformRecorder)
	{
		if (CachedObjectTemplate.IsValid())
		{
			AActor* ActorToRecord = Target.Get();
			if (ActorToRecord)
			{
				USceneComponent* RootComponent = ActorToRecord->GetRootComponent();
				USceneComponent* AttachParent = RootComponent ? RootComponent->GetAttachParent() : nullptr;
				if (AttachParent && !IsOtherActorBeingRecorded(AttachParent->GetOwner()))
				{
					// The object template is marked as bComponentToWorldUpdated=true while the ComponentToWorld doesn't 
					// match the relative location and rotation. So, calling SetRelativeTransform() doesn't work. 
					// Set it directly here.
					CachedObjectTemplate->GetRootComponent()->SetRelativeTransform_Direct(FTransform::Identity);
				}
			}
		}
	}
}

namespace UE::TakeRecorderActorSource::Private
{

static const FName AutoManageAttachmentName("bAutoManageAttachment");
static const FName AutoAttachParentName("AutoAttachParent");
static const FName AutoAttachSocketNameName("AutoAttachSocketName");

/**
 * Whether the component manages its own attachment, detaching while inactive and attaching to its AutoAttachParent on activation.
 * Particle, Niagara and audio components each declare these properties with no common base, so they are found by reflection.
 *
 * @param InComponent	Component to inspect.
 * @return True if the component has bAutoManageAttachment set.
 */
static bool IsAutoManagingAttachment(const USceneComponent& InComponent)
{
	const FBoolProperty* const AutoManageAttachmentProperty = FindFProperty<FBoolProperty>(InComponent.GetClass(), AutoManageAttachmentName);
	return AutoManageAttachmentProperty && AutoManageAttachmentProperty->GetPropertyValue_InContainer(&InComponent);
}

/**
 * Get the parent and socket an auto managed component attaches to on activation.
 *
 * @param InComponent		Component that manages its own attachment.
 * @param OutSocketName		Set to the auto attach socket name.
 * @return The auto attach parent, or nullptr if the component has none.
 */
static USceneComponent* GetAutoAttachParent(const USceneComponent& InComponent, FName& OutSocketName)
{
	const UClass* const ComponentClass = InComponent.GetClass();

	OutSocketName = NAME_None;
	if (const FNameProperty* const AutoAttachSocketNameProperty = FindFProperty<FNameProperty>(ComponentClass, AutoAttachSocketNameName))
	{
		OutSocketName = AutoAttachSocketNameProperty->GetPropertyValue_InContainer(&InComponent);
	}

	const FObjectPropertyBase* const AutoAttachParentProperty = FindFProperty<FObjectPropertyBase>(ComponentClass, AutoAttachParentName);
	return AutoAttachParentProperty ? Cast<USceneComponent>(AutoAttachParentProperty->GetObjectPropertyValue_InContainer(&InComponent)) : nullptr;
}

/**
 * Get the component's attach parent, or, if it is detached and manages its own attachment, its auto attach parent.
 * This is the parent whose duplicate the component's duplicate is attached to, so ordering by it matches EnsureObjectTemplateHasComponent.
 *
 * @param InComponent	Component to inspect.
 * @return The parent, or nullptr if the component has none.
 */
static const USceneComponent* GetResolvedAttachParent(const USceneComponent& InComponent)
{
	if (const USceneComponent* const AttachParent = InComponent.GetAttachParent())
	{
		return AttachParent;
	}

	FName AutoAttachSocketName = NAME_None;
	return IsAutoManagingAttachment(InComponent) ? GetAutoAttachParent(InComponent, AutoAttachSocketName) : nullptr;
}

/**
 * Count the parents above a component, following the same parents its duplicate is attached to, see GetResolvedAttachParent.
 *
 * @param InComponent	Component to measure, may be null.
 * @return The length of the component's parent chain, or zero if it is null or not a scene component.
 */
static int32 GetAttachDepth(const UActorComponent* InComponent)
{
	// An auto attach parent can be attached under the component that names it, so the chain can loop.
	TArray<const USceneComponent*, TInlineAllocator<16>> Chain;
	for (const USceneComponent* Current = Cast<USceneComponent>(InComponent); Current && !Chain.Contains(Current); Current = GetResolvedAttachParent(*Current))
	{
		Chain.Add(Current);
	}

	return FMath::Max(Chain.Num() - 1, 0);
}

/**
 * Stable sort components so that each comes after its attach or auto attach parent, see GetAttachDepth.
 *
 * @param InOutComponents	Components to sort.
 */
static void SortByAttachDepth(TArray<TWeakObjectPtr<UActorComponent>>& InOutComponents)
{
	if (InOutComponents.Num() < 2)
	{
		return;
	}

	// Each depth walks a parent chain, so it is computed once per component rather than once per comparison.
	TArray<TPair<int32, TWeakObjectPtr<UActorComponent>>> ComponentsByDepth;
	ComponentsByDepth.Reserve(InOutComponents.Num());
	for (const TWeakObjectPtr<UActorComponent>& Component : InOutComponents)
	{
		ComponentsByDepth.Emplace(GetAttachDepth(Component.Get()), Component);
	}

	ComponentsByDepth.StableSort([](const TPair<int32, TWeakObjectPtr<UActorComponent>>& A, const TPair<int32, TWeakObjectPtr<UActorComponent>>& B)
		{
			return A.Key < B.Key;
		});

	for (int32 Index = 0; Index < ComponentsByDepth.Num(); ++Index)
	{
		InOutComponents[Index] = ComponentsByDepth[Index].Value;
	}
}

/**
 * Set the parent an auto managed component attaches to on activation.
 *
 * @param InComponent	Component that manages its own attachment.
 * @param InParent		New auto attach parent.
 */
static void SetAutoAttachParent(USceneComponent& InComponent, USceneComponent* InParent)
{
	if (const FObjectPropertyBase* const AutoAttachParentProperty = FindFProperty<FObjectPropertyBase>(InComponent.GetClass(), AutoAttachParentName))
	{
		AutoAttachParentProperty->SetObjectPropertyValue_InContainer(&InComponent, InParent);
	}
}

/**
 * Find the Object Template's counterpart of a component of the recorded actor.
 *
 * A component duplicated onto the Object Template during the take is found through the duplicate map, since its duplicate is given
 * a different name. Any other component is found by comparing relative paths.
 *
 * @param InTemplate				Object Template to search.
 * @param InRecordedActor			Actor being recorded.
 * @param InRecordedComponent		Component to find the counterpart of.
 * @param InDuplicateComponentMap	Components duplicated onto the Object Template, mapped to the recorded components they were duplicated from.
 * @return The template counterpart, or nullptr if there is none, e.g. when the component belongs to another actor.
 */
static USceneComponent* FindTemplateComponent(
	const AActor& InTemplate,
	const AActor& InRecordedActor,
	const USceneComponent& InRecordedComponent,
	const TMap<TWeakObjectPtr<UActorComponent>, TWeakObjectPtr<UActorComponent>>& InDuplicateComponentMap)
{
	for (const TPair<TWeakObjectPtr<UActorComponent>, TWeakObjectPtr<UActorComponent>>& Duplicate : InDuplicateComponentMap)
	{
		USceneComponent* const TemplateDuplicate = Cast<USceneComponent>(Duplicate.Key.Get());
		if (TemplateDuplicate && Duplicate.Value.Get() == &InRecordedComponent)
		{
			return TemplateDuplicate;
		}
	}

	const FString RecordedRelativePath = InRecordedComponent.GetFullName(&InRecordedActor);

	TInlineComponentArray<USceneComponent*> AllTemplateChildren;
	InTemplate.GetComponents(AllTemplateChildren);

	for (USceneComponent* Child : AllTemplateChildren)
	{
		if (Child && Child->GetFullName(&InTemplate) == RecordedRelativePath)
		{
			return Child;
		}
	}

	return nullptr;
}

} // namespace UE::TakeRecorderActorSource::Private

bool UTakeRecorderActorSource::EnsureObjectTemplateHasComponent(UActorComponent* InComponent, UActorComponent*& OutComponent)
{
	check(InComponent);

	//If it's coming from a component that is created from a template defined in the Components section of the Blueprint
	//it will NOT be found as a Component in AllChildren below but it will exist when created so we also exit here.
	//So we only do the check if UserConstructionScript or Instance, with the latter may not be needed.. not sure
	if (InComponent->CreationMethod == EComponentCreationMethod::SimpleConstructionScript)
	{
		return false;
	}
	// Attempt to find the component in our Object Template by comparing relative paths. This might fail in complex dynamic hierarchies if a component
	// is added and removed multiple times at runtime if they don't all end up with unique names but is pretty straightforward logic for now.
	FString NewComponentRelativePath = InComponent->GetFullName(InComponent->GetTypedOuter<AActor>());

	// Sequencer actors are recorded via the possessable path (bTargetIsSequencerActor), so treat them
	// the same as true possessables: compare against the CDO rather than the spawnable template.
	// The spawnable template lives in the source sequence and must not be modified during recording.
	AActor* DestinationActor = (GetRecordToPossessable()) ? Target->GetClass()->GetDefaultObject<AActor>() : CachedObjectTemplate.Get();
	if (!DestinationActor)
	{
		return false;
	}

	TInlineComponentArray<UActorComponent*> AllChildren;
	DestinationActor->GetComponents(AllChildren);

	UActorComponent* FoundComponent = nullptr;
	for (UActorComponent* Child : AllChildren)
	{
		if (Child == nullptr)
		{
			continue;
		}
			
		FString ChildRelativePath = Child->GetFullName(DestinationActor);

		if (NewComponentRelativePath == ChildRelativePath)
		{
			FoundComponent = Child;
			break;
		}
	}

	// If we found the component with the same relative path on either the CDO (for Possessables) or the Object Template (for Spawnables) then
	// there's nothing we need to do.
	if (FoundComponent)
	{
		// Test for a false positive name match. This could occur if multiple components of the same type are duplicated onto the Object Template.
		// A previous duplicate could have the same name as the component that is now being added, even though it has not been duplicated yet.
		if (!DuplicateComponentMap.Contains(FoundComponent))
		{
			return false;
		}
	}

	// Possessables (and sequencer actors on the possessable path) can't have objects dynamically
	// added so if this is a new object and they don't have them, warn the user.
	if (GetRecordToPossessable())
	{
		UE_LOGF(LogTakesCore, Warning, "Actor %ls had dynamically added component at runtime (%ls) but this cannot be saved because we are recording to a possessable, component binding will be broken!",
			*Target->GetName(), *InComponent->GetName());
		return false;
	}

	// Now we'll go through the process of duplicating the new component and updating our Object Template with it so that the bindings work after the fact.
	USceneComponent* TemplateRoot = CachedObjectTemplate->GetRootComponent();
	USceneComponent* AttachToComponent = nullptr;
	FName AttachSocketName = NAME_None;
	USceneComponent* TemplateAutoAttachParent = nullptr;
	bool bClearDuplicateAutoAttachParent = false;
	bool bDetachDuplicate = false;

	// If the new component is a Scene Component then we'll attach it to the correct parent.
	USceneComponent* SceneComponent = Cast<USceneComponent>(InComponent);
	if (SceneComponent)
	{
		USceneComponent* AttachParent = SceneComponent->GetAttachParent();
		AttachSocketName = SceneComponent->GetAttachSocketName();

		// Components that auto manage their attachment detach themselves while inactive and only keep their parent as their auto attach parent,
		// which must also be remapped to the template or it would keep referencing the recorded actor.
		FName AutoAttachSocketName = NAME_None;
		USceneComponent* AutoAttachParent = UE::TakeRecorderActorSource::Private::IsAutoManagingAttachment(*SceneComponent)
			? UE::TakeRecorderActorSource::Private::GetAutoAttachParent(*SceneComponent, AutoAttachSocketName)
			: nullptr;
		if (AutoAttachParent)
		{
			TemplateAutoAttachParent = UE::TakeRecorderActorSource::Private::FindTemplateComponent(*CachedObjectTemplate.Get(), *Target.Get(), *AutoAttachParent, DuplicateComponentMap);

			// An auto attach parent owned by another actor has no counterpart in the Object Template, and the duplicate would otherwise keep
			// referencing it, attaching to the live actor on activation during playback.
			bClearDuplicateAutoAttachParent = !TemplateAutoAttachParent && AutoAttachParent->GetOwner() != SceneComponent->GetOwner();
		}

		// A parent owned by another actor is not in the Object Template, so the duplicate is detached below, as PostProcessCreatedObjectTemplateImpl
		// detaches the template's own components.
		if (TakesUtils::IsAttachParentOwnedByAnotherActor(*SceneComponent))
		{
			bDetachDuplicate = true;
		}
		else if (AttachParent != nullptr)
		{
			AttachToComponent = UE::TakeRecorderActorSource::Private::FindTemplateComponent(*CachedObjectTemplate.Get(), *Target.Get(), *AttachParent, DuplicateComponentMap);

			if (!AttachToComponent)
			{
				UE_LOGF(LogTakesCore, Warning, "Dynamically added component %ls failed to find attach parent %ls in Object Template, attaching to root as fallback!",
					*InComponent->GetName(), *AttachParent->GetName());
				
				AttachToComponent = CachedObjectTemplate->GetRootComponent();
			}
		}
		else if (TemplateAutoAttachParent)
		{
			AttachToComponent = TemplateAutoAttachParent;
			AttachSocketName = AutoAttachSocketName;
		}
	}

	// Named after the recorded component so its binding reads as that component, with a number that keeps it unique within the Object Template.
	// Attach parents are resolved through DuplicateComponentMap first, and the duplicate's possessable is found by the duplicate's own name.
	FName UniqueComponentName = MakeUniqueObjectName(CachedObjectTemplate.Get(), InComponent->GetClass(), InComponent->GetFName());
	OutComponent = Cast<UActorComponent>(StaticDuplicateObject(InComponent, CachedObjectTemplate.Get(), UniqueComponentName, RF_AllFlags & ~RF_Transient));

	// Restore attachment
	if (SceneComponent && AttachToComponent && OutComponent->IsA<USceneComponent>())
	{
		USceneComponent* NewSceneComponent = Cast<USceneComponent>(OutComponent);
		NewSceneComponent->AttachToComponent(AttachToComponent, FAttachmentTransformRules::KeepRelativeTransform, AttachSocketName);
	}
	else if (bDetachDuplicate)
	{
		if (USceneComponent* NewSceneComponent = Cast<USceneComponent>(OutComponent))
		{
			// SetupAttachment does not modify the live parent, which never lists the duplicate as a child.
			NewSceneComponent->SetupAttachment(nullptr);
		}
	}

	if (TemplateAutoAttachParent || bClearDuplicateAutoAttachParent)
	{
		if (USceneComponent* NewSceneComponent = Cast<USceneComponent>(OutComponent))
		{
			UE::TakeRecorderActorSource::Private::SetAutoAttachParent(*NewSceneComponent, TemplateAutoAttachParent);
		}
	}

	// Update our Object Template with a reference to our component
	UE_LOGF(LogTakesCore, Log, "Duplicating Component '%ls' to '%ls' and adding to Spawnable Object Template.", *InComponent->GetPathName(), *OutComponent->GetPathName());
	CachedObjectTemplate->AddInstanceComponent(OutComponent);

	// Save the duplicate component mapping to detect false positive name matches in subsequently added components.
	DuplicateComponentMap.Add(OutComponent, InComponent);

	return true;
}

#if WITH_EDITOR
void UTakeRecorderActorSource::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (PropertyChangedEvent.Property && PropertyChangedEvent.Property->GetFName() == GET_MEMBER_NAME_CHECKED(UTakeRecorderActorSource, Target))
	{
		SetSourceActor(Target);
	}
}

void UTakeRecorderActorSource::PostEditUndo()
{
	Super::PostEditUndo();
	UpdateCachedNumberOfRecordedProperties();
}
#endif // WITH_EDITOR

void UTakeRecorderActorSource::PostLoad()
{
	Super::PostLoad();

#if WITH_EDITORONLY_DATA
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	if (bRecordParentHierarchy)
	{
		SetAttachRecordBehaviour(ETakeRecorderAttachRecordBehaviour::Hierarchy);
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif // WITH_EDITORONLY_DATA
}

void UTakeRecorderActorSource::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	// When we get deserialized from being duplicated we need to update our numbers.
	// This has to be done after the constructor as the Property Map hasn't been deserialized
	// by that point.
	UpdateCachedNumberOfRecordedProperties();

	// NOTE: No ticker registration here. DuplicateObject calls PostInitProperties before
	// PostDuplicate, so the recovery ticker is already registered by the time we reach this
	// function. Registering again would leak the first handle and create a double-tick.
}

void UTakeRecorderActorSource::PostInitProperties()
{
	Super::PostInitProperties();
#if WITH_EDITOR
	if (!IsTemplate())
	{
		// Start a per-tick recovery check as a robust way to handle actor source recovery.
		RecoveryTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateUObject(this, &UTakeRecorderActorSource::TickRecovery)
		);
	}
#endif // WITH_EDITOR
}

void UTakeRecorderActorSource::BeginDestroy()
{
#if WITH_EDITOR
	FTSTicker::GetCoreTicker().RemoveTicker(RecoveryTickerHandle);

	CleanupAttachedDelegates();

#endif
	Super::BeginDestroy();
}

void UTakeRecorderActorSource::RebuildRecordedPropertyMap()
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::RebuildRecordedPropertyMap);
	// Reset our property map before checking the current actor, this allows null actors to
	// empty out the property map in the UI.
	FName RootName = Target.IsLoaded() ? Target->GetFName() : NAME_None;
	RecordedProperties = NewObject<UActorRecorderPropertyMap>(this, MakeUniqueObjectName(GetTransientPackage(), UActorRecorderPropertyMap::StaticClass(), RootName), RF_Transactional);

	//@matth this was making us not be able to record, everything was empty
	//RecordedProperties = NewObject<UActorRecorderPropertyMap>(this, MakeUniqueObjectName(this, UActorRecorderPropertyMap::StaticClass(), RootName), RF_Transactional);
	TrackRecorders.Empty();

	// No target actor means no properties will get recorded
	using namespace UE::TakeRecorderSources;
	if (!Target.IsLoaded() || !FTakeRecorderSourcesModule::Get().CanRecord(FCanRecordArgs(Target.Get())))
	{
		return;
	}

	RecordedProperties->RecordedObject = Target.Get();
	RebuildRecordedPropertyMapRecursive(Target.Get(), RecordedProperties);

	UpdateCachedNumberOfRecordedProperties();
}

void UTakeRecorderActorSource::RebuildRecordedPropertyMapRecursive(const FFieldVariant& InObject, UActorRecorderPropertyMap* PropertyMap, const FString& OuterStructPath)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::RebuildRecordedPropertyMapRecursive);
	ensure(InObject);
	ensure(PropertyMap);

	// // Iterate through our recorders and find any that can record this object that aren't tied to a specific property. Some things
	// we wish to record (such as Transforms) don't have a specific FProperty or UActorComponent associated with them.
	TArray<IMovieSceneTrackRecorderFactory*> ModularFactories = IModularFeatures::Get().GetModularFeatureImplementations<IMovieSceneTrackRecorderFactory>(MovieSceneSectionRecorderFactoryName);
	for (IMovieSceneTrackRecorderFactory* Factory : ModularFactories)
	{
	 	if (InObject.IsUObject() && Factory->CanRecordObject(InObject.ToUObject()))
	 	{
	 		// @sequencer-todo: Instead of defaulting to true this should copy from the global settings
	 		FName PropertyName = FName(*Factory->GetDisplayName().ToString());
	 		FActorRecordedProperty RecordedProperty(PropertyName, true, Factory->GetDisplayName());
	 		PropertyMap->Properties.Add(RecordedProperty);

			// Initialize an instance of this factory's settings object if we haven't already.
			TSubclassOf<UMovieSceneTrackRecorderSettings> FactorySettingsClass = Factory->GetSettingsClass();
			if (FactorySettingsClass)
			{
				InitializeFactorySettingsObject(FactorySettingsClass);
			}
	 	}
	}

	// Iterate through the properties on this object and look for ones marked with CPF_Interp ("Expose for Cinematics") or that have metadata
	// that explicitly specifies a sequence track metadata.

	UStruct* ObjectClass = InObject.IsUObject() ? InObject.ToUObject()->GetClass() : nullptr;
	if (FStructProperty* AsStructProperty = InObject.Get<FStructProperty>())
	{
		ObjectClass = AsStructProperty->Struct;
	}
	check(ObjectClass); // With FProperties ObjectClass can only be obtained from AsStructProperty. If we hit this we need to change this check to an 'if (ObjectClass)'
	for (TFieldIterator<FProperty> It(ObjectClass); It; ++It)
	{
		const bool bIsInterpField = It->HasAllPropertyFlags(CPF_Interp);

	#if WITH_METADATA
		const bool bHasTrackMetadata = It->HasMetaData(SequencerTrackClassMetadataName);
	#else // WITH_METADATA
		const bool bHasTrackMetadata = false;
	#endif // WITH_METADATA

		FString PropertyName = It->GetFName().ToString();
		FString PropertyPath = OuterStructPath + FString(*PropertyName);

		if (bIsInterpField || bHasTrackMetadata)
		{
			bool bFoundRecorder = false;
			FText DebugDisplayName;

			// For each property we look to see if there is a specific recorder that can handle this property. This is the case for
			// properties such as "bVisible" which needs the specific Visibility Recorder (instead of a generic bool property recorder).
			// We fall back to the generic property recorder if we can't find a specific recorder, and if any recorder is found then we
			// create an instance to show up in the UI so the user can still choose to toggle on/off properties (and know that the properties
			// shown there do actually have something trying to record them).
			for (IMovieSceneTrackRecorderFactory* Factory : ModularFactories)
			{
				if ((InObject.IsUObject() && Factory->CanRecordProperty(InObject.ToUObject(), *It))
					||
					// A factory may have special handling for any property of this type.
					(Factory->CanHandlePropertyInstance() && Factory->CanRecordProperty(Target.Get(), *It)))
				{
			 		DebugDisplayName = Factory->GetDisplayName();

					// Initialize an instance of this factory's settings object if we haven't already.
					TSubclassOf<UMovieSceneTrackRecorderSettings> FactorySettingsClass = Factory->GetSettingsClass();
					if (FactorySettingsClass)
					{
						InitializeFactorySettingsObject(FactorySettingsClass);
					}

			 		// Only one recorder gets a chance to record it
			 		bFoundRecorder = true;
			 		break;
				}
			}
			 
			if (!bFoundRecorder)
			{
				// If we didn't find an explicit recorder for the property, we'll fall back to a generic property recorder which simply stores their state changes in a track.
				FMovieScenePropertyTrackRecorderFactory TrackRecorderFactory;
				if (TrackRecorderFactory.CanRecordProperty(Target.Get(), *It))
				{
			 		DebugDisplayName = TrackRecorderFactory.GetDisplayName();
			 		bFoundRecorder = true;

					// Initialize an instance of this factory's settings object if we haven't already.
					TSubclassOf<UMovieSceneTrackRecorderSettings> FactorySettingsClass = TrackRecorderFactory.GetSettingsClass();
					if (FactorySettingsClass)
					{
						InitializeFactorySettingsObject(FactorySettingsClass);
					}
				}
			}

			if (!bFoundRecorder)
			{
				if (FStructProperty* StructProperty = CastField<FStructProperty>(*It)) 
				{
					FString NewOuterStructPath = OuterStructPath + PropertyName + TEXT(".");
					RebuildRecordedPropertyMapRecursive(StructProperty, PropertyMap, NewOuterStructPath);
				}
			}

			if (bFoundRecorder)
			{
				// @sequencer-todo: Instead of defaulting to true this should copy from the global settings
				FActorRecordedProperty RecordedProperty(*PropertyPath, true, DebugDisplayName);
				PropertyMap->Properties.Add(RecordedProperty);
			}
		}

		else if (FStructProperty* StructProperty = CastField<FStructProperty>(*It))
		{
			FString NewOuterStructPath = OuterStructPath + PropertyName + TEXT(".");
			RebuildRecordedPropertyMapRecursive(StructProperty, PropertyMap, NewOuterStructPath);
		}

	}

	// Now try to iterate through any children on this object and continue this process recursively.
	TSet<TWeakObjectPtr<UActorComponent>> PossibleComponents;
	TSet<AActor*> ExternalActorsReferenced;

	if (InObject.IsA<AActor>())
	{
		AActor* Actor = InObject.Get<AActor>();
		
		// Actors only have their Root Component plus any Actor Components (which have no hierarchy)
		// After that the structure is recursive down from the Root Component.
		if (Actor->GetRootComponent())
		{
			PossibleComponents.Add(Actor->GetRootComponent());
		}
		GetActorComponents(Actor, PossibleComponents);
	}
	else if (InObject.IsA<USceneComponent>())
	{
		USceneComponent* SceneComponent = InObject.Get<USceneComponent>();
		GetChildSceneComponents(SceneComponent, PossibleComponents, true);
	}

	NewReferencedActors.Append(ExternalActorsReferenced);

	// Now iterate through our children and build the property map recursively.
	for (TWeakObjectPtr<UActorComponent> Component : PossibleComponents)
	{
		if (!Component.IsValid())
		{
			continue;
		}

		UE_LOGF(LogTakesCore, Log, "Component: %ls EditorOnly: %d Transient: %d", *Component->GetFName().ToString(), Component->IsEditorOnly(), Component->HasAnyFlags(RF_Transient));
		// takerecorder-todo: When merged with Dev Framework, CL 4279185, switch this to checking against
		// IsVisualizationComponent() so that we can exclude things like default component billboards.
		// We also need a deny list of classes, such as those that derive from the input framework that are
		// added at runtime, we don't want to record those.
		if (Component->IsEditorOnly())
		{
			continue;
		}

		UActorRecorderPropertyMap* ComponentPropertyMap = NewObject<UActorRecorderPropertyMap>(this, MakeUniqueObjectName(this, UActorRecorderPropertyMap::StaticClass(), Component->GetFName()), RF_Transactional);
		ComponentPropertyMap->RecordedObject = Component.Get();
		PropertyMap->Children.Add(ComponentPropertyMap);

		RebuildRecordedPropertyMapRecursive(Component.Get(), ComponentPropertyMap);
	}
}

void UTakeRecorderActorSource::UpdateCachedNumberOfRecordedProperties()
{
	if (RecordedProperties)
	{
		RecordedProperties->UpdateCachedValues();
	}
}

void UTakeRecorderActorSource::CleanupAttachedDelegates()
{
#if WITH_EDITOR
	if (!IsEngineExitRequested() && GEngine)
	{
		GEngine->OnLevelActorDetached().RemoveAll(this);
		GEngine->OnLevelActorAttached().RemoveAll(this);
	}
#endif // WITH_EDITOR
}

#if WITH_EDITOR
void UTakeRecorderActorSource::HandleActorAttached(AActor* InChild, const AActor* InParent)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::HandleActorAttached);
	if (InChild == nullptr || InParent == nullptr)
	{
		return;
	}

	if (InChild != Target.Get())
	{
		return;
	}

	// In the case of an attach track, this callback can fire a lot. Therefore, check to see if the attachment has actually changed to
	// a new parent, otherwise return early.
	if (InParent == WeakAttachParent)
	{
		return;
	}

	AActor* NonConstParent = const_cast<AActor*>(InParent);

	if (const UTakeRecorderSubsystem* TRSubsystem = GEngine->GetEngineSubsystem<UTakeRecorderSubsystem>();
		TRSubsystem && TRSubsystem->IsRecording())
	{
		// We don't want to update any logic in the sequencer, but keep track of the attach parent so that we are up to date when we finish recording.
		WeakAttachParent = NonConstParent;
		return;
	}

	if (UE::TakeRecorderActorSource::Private::IsActorSpawnedInActiveSequence(NonConstParent))
	{
		// Defer out of the AttachToComponent broadcast scope: AddAttachTrackInActiveSequence triggers
		// a synchronous sequence re-evaluation whose attach system would re-enter AttachToComponent
		// from inside the outer call's broadcast (not re-entrant). Running next tick lets the outer
		// call unwind first.
		TWeakObjectPtr<AActor> WeakChild(InChild);
		TWeakObjectPtr<AActor> WeakParent(NonConstParent);
		TWeakObjectPtr<UTakeRecorderActorSource> WeakSource(this);
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda(
			[WeakSource, WeakChild, WeakParent](float) -> bool
			{
				TStrongObjectPtr<UTakeRecorderActorSource> StrongSource = WeakSource.Pin();
				TStrongObjectPtr<AActor> StrongChild = WeakChild.Pin();
				TStrongObjectPtr<AActor> StrongParent = WeakParent.Pin();
				if (StrongSource.IsValid() && StrongChild.IsValid() && StrongParent.IsValid())
				{
					if (UE::TakeRecorderActorSource::Private::AddAttachTrackInActiveSequence(
						StrongChild.Get(), StrongParent.Get(), StrongSource.Get()))
					{
						StrongSource->WeakAttachParent = StrongParent.Get();
					}
				}
				return false; // one-shot
			}));
	}
}

void UTakeRecorderActorSource::HandleActorDetached(AActor* InChild, const AActor* InParent)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::HandleActorDetached);
	if (InChild == nullptr || InParent == nullptr)
	{
		return;
	}

	if (InChild != Target.Get())
	{
		return;
	}

	// if this was our parent, clear out weak pointer
	// We will pick this up again the next time the attachment is made.
	if (InParent == WeakAttachParent)
	{
		WeakAttachParent.Reset();
	}
}

#endif // WITH_EDITOR

ETakeRecorderAttachRecordBehaviour UTakeRecorderActorSource::ResolveAttachRecordBehaviour() const
{
	return AttachRecordBehaviour == ETakeRecorderAttachRecordBehaviour::ProjectDefault
		? GetDefault<UTakeRecorderProjectSettings>()->Settings.AttachRecordBehaviour
		: AttachRecordBehaviour;
}

ETakeRecorderSpawnableOverwriteBehavior UTakeRecorderActorSource::ResolveSpawnableOverwriteBehaviour() const
{
	return SpawnableOverwriteBehavior == ETakeRecorderSpawnableOverwriteBehavior::ProjectDefault
		? GetDefault<UTakeRecorderProjectSettings>()->Settings.SpawnableOverwriteBehavior
		: SpawnableOverwriteBehavior;
}

ETakeRecorderActorRecordType UTakeRecorderActorSource::ResolveRecordType() const
{
	if (RecordType == ETakeRecorderActorRecordType::ProjectDefault)
	{
		if (UTakeRecorderSources* Sources = GetTypedOuter<UTakeRecorderSources>())
		{
			return Sources->GetSettings().bRecordToPossessable
				? ETakeRecorderActorRecordType::Possessable
				: ETakeRecorderActorRecordType::Spawnable;
		}
	}

	return RecordType;
}

const FSlateBrush* UTakeRecorderActorSource::GetDisplayIconImpl() const
{
	AActor* TargetActor = Target.Get();
	if (TargetActor)
	{
		return FSlateIconFinder::FindCustomIconBrushForClass(TargetActor->GetClass(), TEXT("ClassThumbnail"));
	}

	return FSlateIconFinder::FindIcon("ClassIcon.Deleted").GetIcon();
}

FText UTakeRecorderActorSource::GetDisplayTextImpl() const
{
	AActor* TargetActor = Target.Get();
	if (TargetActor)
	{
	#if WITH_EDITOR
		return FText::FromString(TargetActor->GetActorLabel());
	#else // WITH_EDITOR
		return FText::FromString(TargetActor->GetName());
	#endif // WITH_EDITOR
	}

	return LOCTEXT("ActorLabel", "Actor (None)");
}

FText UTakeRecorderActorSource::GetAddSourceDisplayTextImpl() const
{
    return LOCTEXT("TakeRecorderDisplayName", "Actor Any");
}

FText UTakeRecorderActorSource::GetCategoryTextImpl() const
{
	AActor* TargetActor = Target.Get();
	if (TargetActor && TargetActor->GetComponentByClass(UCameraComponent::StaticClass()))
	{
		return LOCTEXT("CamerasCategoryLabel", "Cameras");
	}

	return FText();
}


FText UTakeRecorderActorSource::GetDescriptionTextImpl() const
{
	if (Target.IsLoaded())
	{
		UActorRecorderPropertyMap::Cache CachedValues;
		if (RecordedProperties)
		{
			CachedValues = RecordedProperties->CachedPropertyComponentCount();
		}
		return FText::Format(LOCTEXT("ActorDescriptionFormat", "{0} Properties {1} Components"), CachedValues.Properties, CachedValues.Components);
	}
	else
	{
		return LOCTEXT("InvalidActorDescription", "No Target Specified");
	}
}

FGuid UTakeRecorderActorSource::ResolveActorFromSequence(AActor* InActor, ULevelSequence* CurrentSequence) const
{
	return TakesUtils::ResolveActorFromSequence(InActor, CurrentSequence);
}

void UTakeRecorderActorSource::PostProcessCreatedObjectTemplateImpl(AActor* ObjectTemplate)
{
	 // Override the Skeletal Mesh components animation modes so that they can play back the recorded
	 // animation asset instead of their original animation source (such as Animation Blueprint)
	 TInlineComponentArray<USkeletalMeshComponent*> SkeletalMeshComponents;
	 ObjectTemplate->GetComponents(SkeletalMeshComponents);
	 for (USkeletalMeshComponent* SkeletalMeshComponent : SkeletalMeshComponents)
	 {
	 	SkeletalMeshComponent->SetAnimationMode(EAnimationMode::AnimationSingleNode);
	 	SkeletalMeshComponent->bEnableUpdateRateOptimizations = false;
	 	SkeletalMeshComponent->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
	 	SkeletalMeshComponent->SetForcedLOD(1);
	 }

	// The template copies each component's attach parent from the recorded instance, so a component attached to another actor's component
	// would reference that live component from the saved sequence. It is detached instead. Its attach track restores the attachment to the
	// other actor's binding on playback, and its transform track is recorded unattached wherever no attach section applies.
	// SetupAttachment is used as it does not modify the live parent, which never lists the template's component as a child.
	const USceneComponent* TemplateRootComponent = ObjectTemplate->GetRootComponent();
	TInlineComponentArray<USceneComponent*> TemplateSceneComponents;
	ObjectTemplate->GetComponents(TemplateSceneComponents);
	for (USceneComponent* TemplateSceneComponent : TemplateSceneComponents)
	{
		if (TemplateSceneComponent == TemplateRootComponent || TemplateSceneComponent->IsRegistered())
		{
			continue;
		}

		if (TakesUtils::IsAttachParentOwnedByAnotherActor(*TemplateSceneComponent))
		{
			TemplateSceneComponent->SetupAttachment(nullptr);
		}

		// An auto managed component would otherwise attach to the live component it names when it activates during playback.
		if (UE::TakeRecorderActorSource::Private::IsAutoManagingAttachment(*TemplateSceneComponent))
		{
			FName AutoAttachSocketName = NAME_None;
			const USceneComponent* AutoAttachParent = UE::TakeRecorderActorSource::Private::GetAutoAttachParent(*TemplateSceneComponent, AutoAttachSocketName);
			if (AutoAttachParent && AutoAttachParent->GetOwner() != TemplateSceneComponent->GetOwner())
			{
				UE::TakeRecorderActorSource::Private::SetAutoAttachParent(*TemplateSceneComponent, nullptr);
			}
		}
	}

	// Disable auto-possession on recorded Pawns so that when the Spawnable is spawned it doesn't auto-possess the player
	// and override their current live player pawn.
	if (ObjectTemplate->IsA(APawn::StaticClass()))
	{
		APawn* Pawn = CastChecked<APawn>(ObjectTemplate);
		Pawn->AutoPossessPlayer = EAutoReceiveInput::Disabled;
	}

	// Disable any Movement Components so that things such as RotatingMovementComponent or ProjectileMovementComponent don't suddenly
	// start moving and overriding our position at runtime.
	// takerecorder-todo: This should ideally check to see if you recorded the transform of the root object or not before assuming you
	// don't want its movement?
	TInlineComponentArray<UMovementComponent*> MovementComponents;
	ObjectTemplate->GetComponents(MovementComponents);
	for (UMovementComponent* MovementComponent : MovementComponents)
	{
		MovementComponent->bAutoActivate = false;
	}
}

bool UTakeRecorderActorSource::GetTimecodeAndFrame(const FQualifiedFrameTime& InTime, FTimecode& OutTimecode, FFrameNumber& OutFrame) const
{
	const UMovieScene* TargetMovieScene = TargetLevelSequence ? TargetLevelSequence->GetMovieScene() : nullptr;
	if (!TargetMovieScene)
	{
		return false;
	}

	const UMovieScene* RootMovieScene = RootLevelSequence ? RootLevelSequence->GetMovieScene() : nullptr;
	const FFrameRate DisplayRate = RootMovieScene ? RootMovieScene->GetDisplayRate() : TargetMovieScene->GetDisplayRate();

	OutTimecode = FTimecode::FromFrameNumber(InTime.ConvertTo(DisplayRate).FloorToFrame(), DisplayRate);
	OutFrame = InTime.ConvertTo(TargetMovieScene->GetTickResolution()).FloorToFrame();
	return true;
}

bool UTakeRecorderActorSource::GetCachedTimecodeAndFrame(FTimecode& OutTimecode, FFrameNumber& OutFrame) const
{
	const UTakeRecorderSources* Sources = GetTypedOuter<UTakeRecorderSources>();
	if (!::IsValid(Sources) || !Sources->IsRecording())
	{
		return false;
	}

	return GetTimecodeAndFrame(Sources->GetCachedFrameTime(), OutTimecode, OutFrame);
}

bool UTakeRecorderActorSource::PauseRecordingImpl()
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::PauseRecordingImpl);
	// Sources this one added are deliberately not paused with it. ParentSource does not denote a hierarchy, only which source created them.

	// The track recorders are still paused from the earlier pause, so cancelling the pending resume is all that is needed.
	if (bResumePending)
	{
		bResumePending = false;
		return true;
	}

	// Fails until this source's PreRecording has set its target sequence, so a source added part way through a take cannot be paused before it starts.
	FTimecode Timecode;
	FFrameNumber PauseFrame;
	if (!GetCachedTimecodeAndFrame(Timecode, PauseFrame))
	{
		return false;
	}

	TargetAtPause = Target.Get();

	ComponentPathsAtPause.Reset();
	for (const TWeakObjectPtr<UActorComponent>& Component : CachedComponentList)
	{
		if (const UActorComponent* const ComponentPtr = Component.Get())
		{
			ComponentPathsAtPause.Add(FSoftObjectPath(ComponentPtr));
		}
	}

	for (UMovieSceneTrackRecorder* TrackRecorder : TrackRecorders)
	{
		if (!::IsValid(TrackRecorder))
		{
			UE_LOGF(LogTakesCore, Error, "Pause Recording: Actor Source %ls has an invalid recorder.", *Target.GetAssetName());
			continue;
		}

		if (TrackRecorder->PauseRecording(Timecode, PauseFrame) == EMovieSceneTrackRecorderPauseResult::Finished)
		{
			UE_LOGF(
				LogTakesCore, Warning,
				"Pause Recording: Recorder %ls on actor source %ls finished recording rather than pausing. Its track data will contain no data after this point.",
				*TrackRecorder->GetClass()->GetName(), *Target.GetAssetName());
		}
	}

	return true;
}

bool UTakeRecorderActorSource::ResumeRecordingImpl()
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::ResumeRecordingImpl);
	FTimecode Timecode;
	FFrameNumber ResumeFrame;
	if (!GetCachedTimecodeAndFrame(Timecode, ResumeFrame))
	{
		return false;
	}

	// The cached frame has already been sampled, so resuming there would open every section a frame before its first key.
	// The track recorders are resumed by the next TickRecording instead, at the frame it samples.
	bResumePending = true;

	return true;
}

void UTakeRecorderActorSource::ResumeTrackRecorders(const FQualifiedFrameTime& InTime)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::ResumeTrackRecorders);
	FTimecode Timecode;
	FFrameNumber ResumeFrame;
	if (!GetTimecodeAndFrame(InTime, Timecode, ResumeFrame))
	{
		return;
	}

	for (UMovieSceneTrackRecorder* TrackRecorder : TrackRecorders)
	{
		if (!::IsValid(TrackRecorder))
		{
			UE_LOGF(LogTakesCore, Error, "Resume Recording: Actor Source %ls has an invalid recorder.", *Target.GetAssetName());
			continue;
		}

		TrackRecorder->ResumeRecording(Timecode, ResumeFrame);
	}

	// A target replaced during the pause has new components that TickRecording would otherwise all detect as newly added, creating
	// duplicate bindings for components that were already bound. A component matching one the original target had already has a
	// binding, whether or not its track recorders accepted the replacement, so only those are cached. Every other component is left
	// for TickRecording to record as newly added.
	if (AActor* const CurrentTarget = Target.Get();
		CurrentTarget && CurrentTarget != TargetAtPause.Get())
	{
		TSet<TWeakObjectPtr<UActorComponent>> ReplacementComponents;
		const bool bUpdateReferencedActorList = false;
		const bool bLogSkippedComponents = true;
		CollectAllComponents(ReplacementComponents, bUpdateReferencedActorList, bLogSkippedComponents);

		CachedComponentList.Reset();
		for (const TWeakObjectPtr<UActorComponent>& Component : ReplacementComponents)
		{
			if (const UActorComponent* const ComponentPtr = Component.Get();
				ComponentPtr && ComponentPathsAtPause.Contains(FSoftObjectPath(ComponentPtr)))
			{
				CachedComponentList.Add(Component);
			}
		}
	}

	ComponentPathsAtPause.Reset();
	TargetAtPause.Reset();
}

void GetChildBindings(UMovieScene* InMovieScene, const FGuid& InGuid, TArray<FGuid>& OutChildGuids)
{
	for (int32 PossessableIndex = 0; PossessableIndex < InMovieScene->GetPossessableCount(); ++PossessableIndex)
	{
		FMovieScenePossessable& Child = InMovieScene->GetPossessable(PossessableIndex);
		if (Child.GetParent() == InGuid)
		{
			OutChildGuids.Add(Child.GetGuid());

			GetChildBindings(InMovieScene, Child.GetGuid(), OutChildGuids);
		}
	}
}

void UTakeRecorderActorSource::CleanExistingDataFromSequence(const FGuid& ForGuid, ULevelSequence& InSequence)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::CleanExistingDataFromSequence);
	if (ForGuid.IsValid())
	{
		// Check to see if there is a Possessable in this sequence with the specified Guid and remove their old data if needed.
		// Removing the Possessable will remove their bindings which will remove the associated tracks and their data as well.
		UMovieScene* MovieScene = InSequence.GetMovieScene();

	#if WITH_EDITOR
		// Remove the binding for any folder if found to prevent invalid bindings left in folders
		for (UMovieSceneFolder* RootFolder : MovieScene->GetRootFolders())
		{
			if (UMovieSceneFolder* ContainingFolder = RootFolder->FindFolderContaining(ForGuid))
			{
				ContainingFolder->RemoveChildObjectBinding(ForGuid);
				break;
			}
		}
	#endif // WITH_EDITOR

		TArray<FGuid> OutChildGuids;
		GetChildBindings(MovieScene, ForGuid, OutChildGuids);

		MovieScene->RemoveSpawnable(ForGuid);
		MovieScene->RemovePossessable(ForGuid);

		for (auto ChildGuid : OutChildGuids)
		{
			MovieScene->RemovePossessable(ChildGuid);
		}
	}

	// Call any derived class implementation
	CleanExistingDataFromSequenceImpl(ForGuid, InSequence);
}

namespace UE::TakeRecorderActorSource::Private
{

/** Controls whether, and how often, components that are skipped from recording are logged. */
struct FSkipLogging
{
	FSkipLogging()
		: bEnabled(true)
	{
	}

	explicit FSkipLogging(bool bInEnabled, TSet<TWeakObjectPtr<const UActorComponent>>& InReportedComponents)
		: bEnabled(bInEnabled)
		, ReportedComponents(&InReportedComponents)
	{
	}

	/** Returns true if the skip of InComponent should be logged now. Marks InComponent as reported when ReportedComponents is set. */
	bool ShouldLog(const UActorComponent* InComponent) const
	{
		if (!bEnabled)
		{
			return false;
		}

		if (!ReportedComponents)
		{
			return true;
		}

		bool bAlreadyReported = false;
		ReportedComponents->Add(InComponent, &bAlreadyReported);
		return !bAlreadyReported;
	}

private:
	/** If false, skipped components are never logged. */
	bool bEnabled = false;

	/** If non-null, each component is logged at most once and is added here when logged. If null, every skip is logged. */
	TSet<TWeakObjectPtr<const UActorComponent>>* ReportedComponents = nullptr;
};

/**
 * Returns true if the given InComponent has the Tag DoNotRecordTag and is therefore considered excluded.
 * If InSkipLogging allows it, then a Warning is logged when the component is considered excluded.
 */
static bool IsComponentExcludedByTag(const UActorComponent* InComponent, const FSkipLogging& InSkipLogging)
{
	if (!InComponent->ComponentHasTag(DoNotRecordTag))
	{
		return false;
	}

	if (InSkipLogging.ShouldLog(InComponent))
	{
		UE_LOGF(LogTakesCore, Warning, "Skipping record component: %ls with do not record tag", *InComponent->GetName());
	}
	return true;
}

/**
 * Common checks performed to confirm if the InComponent should be recorded or not. Runs CanRecord from InModule.
 * If InSkipLogging allows it, then messages are logged when the component is skipped or considered excluded.
 */
static bool ShouldRecordComponent(UActorComponent* InComponent, UE::TakeRecorderSources::FTakeRecorderSourcesModule& InModule, const FSkipLogging& InSkipLogging)
{
	if (IsComponentExcludedByTag(InComponent, InSkipLogging))
	{
		return false;
	}

	if (!InModule.CanRecord(UE::TakeRecorderSources::FCanRecordArgs(InComponent)))
	{
		if (InSkipLogging.ShouldLog(InComponent))
		{
			// GetName is still safe if the delegate destroyed the component, as garbage collection cannot run during this check.
			UE_LOGF(LogTakesCore, Warning, "Skipping record component: %ls because an external module skipped it", *InComponent->GetName());
		}
		return false;
	}

	// This is an extra protection as nothing prevents CanRecord delegates from destroying the component they are asked about.
	return ::IsValid(InComponent);
}

/**
 * Adds the components in InActorComponents that should be recorded for InTarget to OutComponents.
 * Scene components attached within InTarget's own hierarchy are skipped, as CollectSceneComponents gathers them from InTarget's root.
 * A non root scene component that is unattached, or attached to another actor's component, heads a hierarchy outside the root's, so it is added
 * here, but its attach children are not; callers that need them must walk its hierarchy as well. Each one added is also appended to
 * OutComponentsOutsideRootHierarchy if set.
 */
static void FilterActorComponents(
	const AActor* InTarget,
	TConstArrayView<TObjectPtr<UActorComponent>> InActorComponents,
	UE::TakeRecorderSources::FTakeRecorderSourcesModule& InModule,
	TSet<TWeakObjectPtr<UActorComponent>>& OutComponents,
	const FSkipLogging& InSkipLogging,
	TArray<TObjectPtr<USceneComponent>>* OutComponentsOutsideRootHierarchy = nullptr)
{
	OutComponents.Reserve(InActorComponents.Num());

	const USceneComponent* TargetRootComponent = InTarget ? InTarget->GetRootComponent() : nullptr;

	for (UActorComponent* ActorComponent : InActorComponents)
	{
		// A CanRecord delegate for an earlier component may have destroyed this one.
		if (!::IsValid(ActorComponent))
		{
			continue;
		}

		// Attached scene components are gathered in CollectSceneComponents(), apart from non root components attached to another actor's
		// component, which are outside the root hierarchy. The root is always gathered there, as the actor's own attach track records it.
		USceneComponent* SceneComponent = Cast<USceneComponent>(ActorComponent);
		if (SceneComponent
			&& SceneComponent->GetAttachParent()
			&& (SceneComponent == TargetRootComponent || !TakesUtils::IsAttachParentOwnedByAnotherActor(*SceneComponent)))
		{
			continue;
		}

		if (ActorComponent->GetOwner() != InTarget)
		{
			if (InSkipLogging.ShouldLog(ActorComponent))
			{
				UE_LOGF(LogTakesCore, Warning, "Unsupported Functionality: Actor Component: %ls is owned by another Actor: %ls, skipping record!",
					*ActorComponent->GetName(), *GetNameSafe(ActorComponent->GetOwner()));
			}
			continue;
		}

		if (!ShouldRecordComponent(ActorComponent, InModule, InSkipLogging))
		{
			continue;
		}

		OutComponents.Add(ActorComponent);

		if (OutComponentsOutsideRootHierarchy && SceneComponent && SceneComponent != TargetRootComponent)
		{
			OutComponentsOutsideRootHierarchy->Add(SceneComponent);
		}
	}
}

/**
 * Returns true if InChildComponent, a valid direct attach child within InTarget's hierarchy, should be recorded by the source targeting InTarget.
 * Children without an owner are never recorded.
 * When bUpdateReferencedActorList is true, owners of components from other actors are added to InOutReferencedActors where required, and logged.
 * When InSkipLogging allows it, components skipped by the DoNotRecordTag or a CanRecord delegate are logged.
 */
static bool ShouldRecordChildSceneComponent(const AActor* InTarget, USceneComponent* InChildComponent, UE::TakeRecorderSources::FTakeRecorderSourcesModule& InModule,
	TSet<AActor*>& InOutReferencedActors, bool bUpdateReferencedActorList, const FSkipLogging& InSkipLogging)
{
	AActor* ChildOwner = InChildComponent->GetOwner();
	if (!ChildOwner)
	{
		return false;
	}

	// If this scene component is owned by another Actor we have to make a complicated decision. In general, we don't want to record
	// components that are owned by another Actor because if that Actor is also being recorded we end up with duplicate bindings in the resulting
	// sequence. To solve this one, we want to create a recording for the Actor that owns that component (if it's not already being recorded) and
	// re-create the effect using Attach tracks in Sequencer.
	// Unfortunately, this leads to its own set of problems. In a situation where a complex hierarchy has been created via the World Outliner and you
	// are recording the root object, it will create bindings for all children as they will all show up as belonging to different actors and we'll create
	// a recording for each one. This isn't desirable either so we could just not record components that belong to other actors unless you specifically add
	// them. In the usual twist of fate this isn't desirable either as character setups (especially QAPawn) use a separate actor for inventory and hot-swap
	// which gun your Pawn is holding by changing the attachment of the weapon skeletal mesh. In this case we do want to record the separate actor automatically
	// as it's pretty hard for the user to add the player already, much less actors the player spawns.
	// The current solution is as follows:
	// If the Scene Component is the Root Component of its owner then we do NOT add that actor to be recorded. This solves the case of nestled hierarchies. Do not recurse children.
	// If the Scene Component is not the Root Component of its owner, then we DO add the owner actor to be recorded (but skip the component as that actor will record it)
	// If the Scene Component's owner is spawned at Runtime, we record it.
	if (ChildOwner != InTarget)
	{
		// Components owned by another actor are never recorded by this source; only collect/log them if the caller cares.
		if (!bUpdateReferencedActorList)
		{
			return false;
		}

	#if WITH_EDITOR
		const UWorld* OwnerWorld = ChildOwner->GetWorld();
		const bool bActorIsTemporary = GEditor && OwnerWorld && (OwnerWorld->WorldType == EWorldType::PIE && !GEditor->ObjectsThatExistInEditorWorld.Get(ChildOwner));
	#else // WITH_EDITOR
		const bool bActorIsTemporary = false;
	#endif // WITH_EDITOR

		if (bActorIsTemporary)
		{
			UE_LOGF(LogTakesCore, Log, "Detected Runtime-Spawned Actor %ls that is attached to current hierarchy. Adding Actor to list to be recorded so we can re-create this hierarchy through Attach Tracks!",
				*InChildComponent->GetName());
			InOutReferencedActors.Add(ChildOwner);
		}
		else if (InChildComponent == ChildOwner->GetRootComponent())
		{
			UE_LOGF(LogTakesCore, Warning, "Detected Root Component %ls on Actor %ls attached to current hierarchy. Skipping the automatic addition of this actor to the Recording to avoid recording hierarchies created in the World Outliner!",
				*InChildComponent->GetName(), *ChildOwner->GetName());
		}
		else
		{
			UE_LOGF(LogTakesCore, Log, "Detected Component %ls from Actor %ls that is attached to current hierarchy. Adding Actor to list to be recorded so we can re-create this hierarchy through Attach Tracks!",
				*InChildComponent->GetName(), *ChildOwner->GetName());
			InOutReferencedActors.Add(ChildOwner);
		}

		return false;
	}

	return ShouldRecordComponent(InChildComponent, InModule, InSkipLogging);
}

} // namespace UE::TakeRecorderActorSource::Private

void UTakeRecorderActorSource::GetAllComponents(TSet<TWeakObjectPtr<UActorComponent>>& OutArray, bool bUpdateReferencedActorList)
{
	const bool bLogSkippedComponents = true;
	CollectAllComponents(OutArray, bUpdateReferencedActorList, bLogSkippedComponents);
}

void UTakeRecorderActorSource::CollectAllComponents(
	TSet<TWeakObjectPtr<UActorComponent>>& OutArray,
	bool bUpdateReferencedActorList,
	bool bLogSkippedComponents,
	TArray<TObjectPtr<USceneComponent>>* OutComponentsAttachedToAnotherActor)
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::CollectAllComponents);
	if (Target.IsLoaded())
	{
		CollectActorComponents(Target.Get(), OutArray, bUpdateReferencedActorList, bLogSkippedComponents, OutComponentsAttachedToAnotherActor);
		CollectSceneComponents(Target->GetRootComponent(), OutArray, bUpdateReferencedActorList, bLogSkippedComponents);
	}
}

void UTakeRecorderActorSource::GetSceneComponents(USceneComponent* OnSceneComponent, TSet<TWeakObjectPtr<UActorComponent>>& OutArray, bool bUpdateReferencedActorList)
{
	const bool bLogSkippedComponents = true;
	CollectSceneComponents(OnSceneComponent, OutArray, bUpdateReferencedActorList, bLogSkippedComponents);
}

void UTakeRecorderActorSource::CollectSceneComponents(USceneComponent* OnSceneComponent, TSet<TWeakObjectPtr<UActorComponent>>& OutArray, bool bUpdateReferencedActorList, bool bLogSkippedComponents)
{
	if (!::IsValid(OnSceneComponent))
	{
		return;
	}

	UE::TakeRecorderSources::FTakeRecorderSourcesModule& Module = UE::TakeRecorderSources::FTakeRecorderSourcesModule::Get();
	const UE::TakeRecorderActorSource::Private::FSkipLogging SkipLogging(bLogSkippedComponents, ReportedSkippedComponents);

	// The member is moved so a re-entrant call cannot change the stack while it is in use.
	TArray<TWeakObjectPtr<USceneComponent>> PendingComponents = MoveTemp(ScratchPendingSceneComponents);

	auto PushAcceptedChildren = [this, &PendingComponents, &Module, bUpdateReferencedActorList, &SkipLogging](const USceneComponent* InParent)
	{
		const int32 FirstChildIndex = PendingComponents.Num();
		for (USceneComponent* ChildComponent : InParent->GetAttachChildren())
		{
			if (ChildComponent)
			{
				PendingComponents.Add(ChildComponent);
			}
		}

		// Filter after copying so CanRecord delegates cannot change the attach children while they are iterated.
		int32 AcceptedEndIndex = FirstChildIndex;
		for (int32 ChildIndex = FirstChildIndex; ChildIndex < PendingComponents.Num(); ++ChildIndex)
		{
			USceneComponent* ChildComponent = PendingComponents[ChildIndex].Get();
			if (ChildComponent
				&& UE::TakeRecorderActorSource::Private::ShouldRecordChildSceneComponent(Target.Get(), ChildComponent, Module, NewReferencedActors, bUpdateReferencedActorList, SkipLogging))
			{
				PendingComponents[AcceptedEndIndex] = ChildComponent;
				++AcceptedEndIndex;
			}
		}
		PendingComponents.SetNum(AcceptedEndIndex, EAllowShrinking::No);

		// Reversed so siblings are visited in attach order.
		Algo::Reverse(PendingComponents.GetData() + FirstChildIndex, AcceptedEndIndex - FirstChildIndex);
	};

	PendingComponents.Add(OnSceneComponent);

	while (!PendingComponents.IsEmpty())
	{
		// CanRecord delegates for other components may have destroyed this one since it was accepted.
		USceneComponent* SceneComponent = PendingComponents.Pop(EAllowShrinking::No).Get();
		if (!SceneComponent)
		{
			continue;
		}

		// Children are already checked for the tag when accepted, but a CanRecord delegate may have tagged one since.
		if (SceneComponent->ComponentHasTag(DoNotRecordTag))
		{
			if (SkipLogging.ShouldLog(SceneComponent))
			{
				UE_LOGF(LogTakesCore, Verbose, "Skipping record component: %ls with do not record tag", *SceneComponent->GetName());
			}
			continue;
		}

		OutArray.Add(SceneComponent);
		PushAcceptedChildren(SceneComponent);
	}

	PendingComponents.Reset();
	ScratchPendingSceneComponents = MoveTemp(PendingComponents);
}

void UTakeRecorderActorSource::GetChildSceneComponents(USceneComponent* OnSceneComponent, TSet<TWeakObjectPtr<UActorComponent>>& OutArray, bool bUpdateReferencedActorList)
{
	if (OnSceneComponent)
	{
		const bool bIncludeAllDescendants = false;
		TArray<USceneComponent*> OutDirectChildren;
		OnSceneComponent->GetChildrenComponents(bIncludeAllDescendants, OutDirectChildren);
		
		using namespace UE::TakeRecorderSources;
		FTakeRecorderSourcesModule& Module = FTakeRecorderSourcesModule::Get();
		const UE::TakeRecorderActorSource::Private::FSkipLogging SkipLogging;

		for (USceneComponent* SceneComponent : OutDirectChildren)
		{
			if (::IsValid(SceneComponent)
				&& UE::TakeRecorderActorSource::Private::ShouldRecordChildSceneComponent(Target.Get(), SceneComponent, Module, NewReferencedActors, bUpdateReferencedActorList, SkipLogging))
			{
				OutArray.Add(SceneComponent);
			}
		}
	}
}

void UTakeRecorderActorSource::GetActorComponents(AActor* OnActor, TSet<TWeakObjectPtr<UActorComponent>>& OutArray) const
{
	if (OnActor)
	{
		TInlineComponentArray<TObjectPtr<UActorComponent>> ActorComponents(OnActor);
		const UE::TakeRecorderActorSource::Private::FSkipLogging SkipLogging;
		UE::TakeRecorderActorSource::Private::FilterActorComponents(Target.Get(), ActorComponents, UE::TakeRecorderSources::FTakeRecorderSourcesModule::Get(), OutArray, SkipLogging);
	}
}

void UTakeRecorderActorSource::CollectActorComponents(
	AActor* OnActor,
	TSet<TWeakObjectPtr<UActorComponent>>& OutArray,
	bool bUpdateReferencedActorList,
	bool bLogSkippedComponents,
	TArray<TObjectPtr<USceneComponent>>* OutComponentsAttachedToAnotherActor)
{
	if (!OnActor)
	{
		return;
	}

	// The member is moved so a re-entrant call cannot change the array while it is iterated.
	TArray<TObjectPtr<UActorComponent>> ActorComponents = MoveTemp(ScratchActorComponents);
	OnActor->GetComponents(ActorComponents);
	const UE::TakeRecorderActorSource::Private::FSkipLogging SkipLogging(bLogSkippedComponents, ReportedSkippedComponents);
	TArray<TObjectPtr<USceneComponent>> ComponentsOutsideRootHierarchy = MoveTemp(ScratchComponentsOutsideRootHierarchy);
	UE::TakeRecorderActorSource::Private::FilterActorComponents(Target.Get(), ActorComponents, UE::TakeRecorderSources::FTakeRecorderSourcesModule::Get(), OutArray, SkipLogging,
		&ComponentsOutsideRootHierarchy);

	// The children of components outside the root hierarchy are gathered here to match the property map, which RebuildRecordedPropertyMapRecursive
	// builds by recursing into the children of each component. Otherwise they would drop out while their parent is detached, such as a weapon mesh
	// while unequipped, and be recorded again as new components when it is reattached.
	for (USceneComponent* SceneComponent : ComponentsOutsideRootHierarchy)
	{
		// A CanRecord delegate run while walking an earlier component may have destroyed this one.
		if (!::IsValid(SceneComponent))
		{
			continue;
		}

		// Only a component attached to another actor's component reaches here with an attach parent.
		if (OutComponentsAttachedToAnotherActor && SceneComponent->GetAttachParent())
		{
			OutComponentsAttachedToAnotherActor->Add(SceneComponent);
		}

		// Most of these components have no children, such as those that auto manage their attachment while detached, so they are not walked.
		if (!SceneComponent->GetAttachChildren().IsEmpty())
		{
			CollectSceneComponents(SceneComponent, OutArray, bUpdateReferencedActorList, bLogSkippedComponents);
		}
	}

	ComponentsOutsideRootHierarchy.Reset();
	ScratchComponentsOutsideRootHierarchy = MoveTemp(ComponentsOutsideRootHierarchy);

	ActorComponents.Reset();
	ScratchActorComponents = MoveTemp(ActorComponents);
}

void UTakeRecorderActorSource::CreateNewActorSourceForReferencedActors()
{
	UE_SCOPED_TAKESOURCES_TRACE(UTakeRecorderActorSource::CreateNewActorSourceForReferencedActors);
	UTakeRecorderSources* SourcesList = GetTypedOuter<UTakeRecorderSources>();
	if (!::IsValid(SourcesList))
	{
		return;
	}

	ForEachNewAllowedUnrecordedActor(NewReferencedActors, [this, SourcesList](AActor* InActor)
	{
		// We don't use AddSource on the UTakeRecorderSources because this is called from functions that also adds returned items to the Source List. This prevents a 
		// double add from occurring.
		UTakeRecorderActorSource* ActorSource = NewObject<UTakeRecorderActorSource>(SourcesList, UTakeRecorderActorSource::StaticClass(), NAME_None, RF_Transactional);
		ActorSource->ParentSource = this;

		// We add it to the class list so that we can clean up the recording when we finish.
		AddedActorSources.Add(ActorSource);

		// Setting the source actor through the function ensures internal property maps are also updated.
		ActorSource->SetSourceActor(InActor);

		// For consistency in the hierarchy, actor sources should have the same state as the source automatically adding them
		ActorSource->RecordType = RecordType;
	});
	NewReferencedActors.Reset();
}

bool UTakeRecorderActorSource::IsOtherActorBeingRecorded(AActor* OtherActor) const
{
	return TakeRecorderSourcesUtils::IsActorBeingRecorded(this, OtherActor);
}

FGuid UTakeRecorderActorSource::GetRecordedActorGuid(class AActor* OtherActor) const
{
	return TakeRecorderSourcesUtils::GetRecordedActorGuid(this, OtherActor);
}

ULevelSequence* UTakeRecorderActorSource::GetLevelSequence(const AActor* OtherActor)
{
	return TakeRecorderSourcesUtils::GetLevelSequence(this, OtherActor, RootLevelSequence);
}

FTransform UTakeRecorderActorSource::GetRecordedActorAnimationInitialRootTransform(class AActor* OtherActor) const
{
	return TakeRecorderSourcesUtils::GetRecordedActorAnimationInitialRootTransform(this, OtherActor);
}

FMovieSceneSequenceID UTakeRecorderActorSource::GetLevelSequenceID(class AActor* OtherActor)
{
	return TakeRecorderSourcesUtils::GetLevelSequenceID(this, OtherActor, RootLevelSequence);
}

FTrackRecorderSettings UTakeRecorderActorSource::GetTrackRecorderSettings() const
{
	FTrackRecorderSettings TrackRecorderSettings;

	UTakeRecorderSources* Sources = GetTypedOuter<UTakeRecorderSources>();
	if (!Sources)
	{
		return TrackRecorderSettings;
	}
			
	FTakeRecorderParameters Parameters;
	Parameters.User = GetDefault<UTakeRecorderUserSettings>()->Settings;
	Parameters.Project = GetDefault<UTakeRecorderProjectSettings>()->Settings;

#if WITH_EDITOR
	const bool bShouldSavedRecordedAssets = Sources->GetSettings().bSaveRecordedAssets || GEditor == nullptr;
#else // WITH_EDITOR
	const bool bShouldSavedRecordedAssets = Sources->GetSettings().bSaveRecordedAssets;
#endif // WITH_EDITOR

	TrackRecorderSettings.bRecordToPossessable = GetRecordToPossessable();
	TrackRecorderSettings.bReduceKeys = bReduceKeys;
	TrackRecorderSettings.bRemoveRedundantTracks = Parameters.User.bRemoveRedundantTracks;
	TrackRecorderSettings.bSaveRecordedAssets = bShouldSavedRecordedAssets;
	TrackRecorderSettings.ReduceKeysTolerance = Parameters.User.ReduceKeysTolerance;
	TrackRecorderSettings.bDespawnOnPause = Parameters.User.bDespawnOnPause;
	TrackRecorderSettings.AttachRecordBehaviour = ResolveAttachRecordBehaviour();

	TrackRecorderSettings.DefaultTracks = Parameters.Project.DefaultTracks;
	TrackRecorderSettings.IncludeAnimationNames = IncludeAnimationNames;
	TrackRecorderSettings.ExcludeAnimationNames = ExcludeAnimationNames;

	TrackRecorderSettings.TransformOrigin = Sources->GetSettings().TransformOrigin;

	return TrackRecorderSettings;
}

const IMovieSceneTrackRecorderHost* UTakeRecorderActorSource::AsTrackRecorderHost() const
{
	return this;
}

bool UTakeRecorderActorSource::IsActorSourceForActor(const AActor* Actor) const
{
#if WITH_EDITOR
	return Actor && Target.LoadSynchronous() && Actor->GetActorLabel() == Target->GetActorLabel();
#else
	// branch untested
	return Actor == Target;
#endif
}

bool UTakeRecorderActorSource::GetRecordedActor(TObjectPtr<AActor>& OutActor) const
{
	// Get and not LoadSynchronous: an unresolved target records nothing, and loading here would stall the caller.
	OutActor = Target.Get();
	return true;
}

bool UTakeRecorderActorSource::OverwriteExistingTrackData() const
{
	const UTakeRecorderSubsystem* TakeRecorderSubsystem = GEngine->GetEngineSubsystem<UTakeRecorderSubsystem>();
	check(TakeRecorderSubsystem);

	// Sequencer-managed actors (spawnables or possessables with the SequencerActor tag) are
	// recorded via the possessable path, but should respect SpawnableOverwriteBehavior rather
	// than always overwriting. Only short-circuit to true for true (non-Sequencer) possessables.
	const bool bIsTruePossessable = GetRecordToPossessable() && !bTargetIsSequencerActor;
	if ((!TakeRecorderSubsystem->IsRecordingUsingExistingSequence() || bIsTruePossessable) && !bTargetIsSequencerActor)
	{
		// If we're creating a completely new recording or using possessables we always want to overwrite.
		return true;
	}

	switch (SpawnableOverwriteBehavior)
	{
	case ETakeRecorderSpawnableOverwriteBehavior::OverwriteLegacy:
		return true;

	case ETakeRecorderSpawnableOverwriteBehavior::CreateNew:
		return false;

	case ETakeRecorderSpawnableOverwriteBehavior::ProjectDefault:
		if (bTargetIsSequencerActor)
		{
			// For Sequencer-managed actors, the default behavior is to preserve existing track
			// data. The user must explicitly set OverwriteLegacy to re-record over it.
			return false;
		}
		if (const UTakeRecorderSources* SourcesList = GetTypedOuter<UTakeRecorderSources>())
		{
			return SourcesList->GetSettings().SpawnableOverwriteBehavior == ETakeRecorderSpawnableOverwriteBehavior::OverwriteLegacy;
		}
		break;

	default:
		break;
	}

	return Super::OverwriteExistingTrackData();
}

void UTakeRecorderActorSource::PreRemove()
{
	CleanupAttachedDelegates();
}

void UTakeRecorderActorSource::SetAttachRecordBehaviour(ETakeRecorderAttachRecordBehaviour InAttachRecordBehaviour)
{
	AttachRecordBehaviour = InAttachRecordBehaviour;
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	bRecordParentHierarchy = (AttachRecordBehaviour == ETakeRecorderAttachRecordBehaviour::Hierarchy);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void UTakeRecorderActorSource::SetRecordParentHierarchy(bool bValue)
{
	SetAttachRecordBehaviour(bValue
		? ETakeRecorderAttachRecordBehaviour::Hierarchy
		: ETakeRecorderAttachRecordBehaviour::None);
}

void UTakeRecorderActorSource::SetSourceActor(TSoftObjectPtr<AActor> InTarget)
{
	Target = InTarget;

	TrackTint = FColor(67, 148, 135);
	if (AActor* Actor = InTarget.Get())
	{
	#if WITH_EDITOR
		CachedActorLabel = Actor->GetActorLabel();

		// if the target is also attached to a parent, handle that now
		if (AActor* ParentActor = Actor->GetAttachParentActor())
		{
			HandleActorAttached(Actor, ParentActor);
		}

	#else // WITH_EDITOR
		CachedActorLabel = Actor->GetName();
	#endif // WITH_EDITOR
		bTargetIsSequencerActor = FMovieSceneSpawnableAnnotation::Find(Actor).IsSet();
		if (Actor->GetComponentByClass(UCameraComponent::StaticClass()))
		{
			TrackTint = FColor(148, 67, 108);
		}
	}

	// Whenever the actor to record changes we need to rebuild the recorded property map as it
	// displays all possible properties/components to record for the current actor class.
	RebuildRecordedPropertyMap();
}

bool UTakeRecorderActorSource::CheckIfBindingCanBeReused(const UE::TakesCore::FActorSequenceInformation& SequenceInfo) const
{
	return SequenceInfo.IsPossessable() && SequenceInfo.GetControllingSequenceID() == MovieSceneSequenceID::Root;
}

bool UTakeRecorderActorSource::GetRecordToPossessable() const
{	
	if (TargetLevelSequence && !bTargetLevelSequenceAllowsSpawnableObjects)
	{
		return true;
	}
	
	// In non-editor worlds, we should defer to the record type versus what the global spawnable specifices.  This is to address cases where we change
	// the recording type on pre-recording. See UE-306474.
	if (Target.IsLoaded() && Target->GetWorld() && Target->GetWorld()->WorldType == EWorldType::Editor && !AllowsSpawnableObjects())
	{
		return true;
	}

	return ResolveRecordType() == ETakeRecorderActorRecordType::Possessable;
}

void UTakeRecorderActorSource::SetIsTemporarySource(bool bValue)
{
	bIsTemporarySource = bValue;
}

void UTakeRecorderActorSource::InitializeFactorySettingsObject(TSubclassOf<UMovieSceneTrackRecorderSettings> InClass)
{
	ensure(InClass);

	bool bHasExisting = false;
	for (UObject* ExistingSetting : FactorySettings)
	{
		if (ExistingSetting->GetClass() == InClass)
		{
			bHasExisting = true;
		}
	}

	// We only want to add it to the list if we don't already have it so that only one instance shows up in the UI
	// regardless of how many instances of this factory are recording.
	if (!bHasExisting)
	{
		UMovieSceneTrackRecorderSettings* NewSettingsObject = NewObject<UMovieSceneTrackRecorderSettings>(this, InClass, NAME_None, RF_Transactional);
		FactorySettings.Add(NewSettingsObject);
	}
}

UMovieSceneTrackRecorderSettings* UTakeRecorderActorSource::GetSettingsObjectForFactory(TSubclassOf<UMovieSceneTrackRecorderSettings> InClass) const
{
	for (UObject* ExistingSetting : FactorySettings)
	{
		if (ExistingSetting->GetClass() == InClass)
		{
			return Cast<UMovieSceneTrackRecorderSettings>(ExistingSetting);
		}
	}

	// Most factories won't have a settings object and that's okay!
	return nullptr;
}

FString UTakeRecorderActorSource::GetSubsceneTrackName(ULevelSequence* InSequence) const
{
#if WITH_EDITOR
	if (const UTakeMetaData* TakeMetaData = InSequence->FindMetaData<UTakeMetaData>())
	{
		if (const UMovieSceneAnimationTrackRecorderEditorSettings* Settings = GetBestTrackRecorderEditorSettings())
		{
			UTakeRecorderNamingTokensContext* Context = NewObject<UTakeRecorderNamingTokensContext>();
			Context->Actor = Target.LoadSynchronous();
			return TakeMetaData->GenerateAssetPath(Settings->AnimationTrackName.ToString(), Context);
		}
	}
#endif // WITH_EDITOR
	
	if (Target.IsLoaded())
	{
	#if WITH_EDITOR
		return Target->GetActorLabel();
	#else // WITH_EDITOR
		return Target->GetName();
	#endif // WITH_EDITOR
	}

	return Super::GetSubsceneTrackName(InSequence);
}

FString UTakeRecorderActorSource::GetSubsceneAssetName(ULevelSequence* InSequence) const
{
#if WITH_EDITOR
	if (const UTakeMetaData* TakeMetaData = InSequence->FindMetaData<UTakeMetaData>())
	{
		if (const UMovieSceneAnimationTrackRecorderEditorSettings* Settings = GetBestTrackRecorderEditorSettings())
		{
			UTakeRecorderNamingTokensContext* Context = NewObject<UTakeRecorderNamingTokensContext>();
			Context->Actor = Target.LoadSynchronous();
			return TakeMetaData->GenerateAssetPath(Settings->AnimationAssetName, Context);
		}
	}
#endif // WITH_EDITOR
	
	if (Target.IsLoaded())
	{
	#if WITH_EDITOR
		return Target->GetActorLabel();
	#else // WITH_EDITOR
		return Target->GetName();
	#endif // WITH_EDITOR
	}

	return Super::GetSubsceneAssetName(InSequence);
}

void UTakeRecorderActorSource::AddContentsToFolder(UMovieSceneFolder* InFolder)
{
	InFolder->AddChildObjectBinding(CachedObjectBindingGuid);
}

bool UTakeRecorderActorSource::ShouldCreateFolderForContents() const
{
	// If our target is already driven by a sequence, we dont want to create new folders. Otherwise yes.
	return !UE::TakesCore::FActorSequenceInformation(GetRootLevelSequence(), Target.Get()).IsControlledBySequence();
}

UActorRecorderPropertyMap* UTakeRecorderActorSource::GetPropertyMapForComponentRecursive(UActorComponent* InComponent, UActorRecorderPropertyMap* CurrentPropertyMap)
{
	check(CurrentPropertyMap);
	if (CurrentPropertyMap->RecordedObject.Get() == InComponent)
	{
		return CurrentPropertyMap;
	}

	for (UActorRecorderPropertyMap* Child : CurrentPropertyMap->Children)
	{
		UActorRecorderPropertyMap* ChildMap = GetPropertyMapForComponentRecursive(InComponent, Child);
		if (ChildMap)
		{
			return ChildMap;
		}
	}

	return nullptr;
}

UActorRecorderPropertyMap* UTakeRecorderActorSource::GetParentPropertyMapForComponent(UActorComponent* InComponent)
{
	check(InComponent);

	if (USceneComponent* SceneComponent = Cast<USceneComponent>(InComponent))
	{
		USceneComponent* AttachParent = SceneComponent->GetAttachParent();
		if (AttachParent && !TakesUtils::IsAttachParentOwnedByAnotherActor(*SceneComponent))
		{
			return GetPropertyMapForComponentRecursive(AttachParent, RecordedProperties);
		}
	}

	// ActorComponents, Root Scene Components and components attached to another actor's component will go through this path and we'll use
	// the root actor property map, matching where RebuildRecordedPropertyMapRecursive places them.
	return RecordedProperties;
}

#undef LOCTEXT_NAMESPACE // "UTakeRecorderActorSource"
