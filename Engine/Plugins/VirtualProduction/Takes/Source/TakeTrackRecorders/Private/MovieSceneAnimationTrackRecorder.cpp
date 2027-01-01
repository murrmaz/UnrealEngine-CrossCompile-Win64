// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TrackRecorders/MovieSceneAnimationTrackRecorder.h"
#include "Animation/Skeleton.h"
#include "AssetRegistry/AssetData.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "TrackRecorders/MovieSceneAnimationTrackRecorderSettings.h"
#include "TakesUtils.h"
#include "TakeMetaData.h"
#include "Tracks/MovieSceneSkeletalAnimationTrack.h"
#include "Sections/MovieSceneSkeletalAnimationSection.h"
#include "MovieScene.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/SkinnedMeshComponent.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimationRecordingSettings.h"
#include "Engine/TimecodeProvider.h"
#include "Engine/Engine.h"
#include "GameFramework/Actor.h"
#include "LevelSequence.h"
#include "Misc/App.h"
#include "Misc/QualifiedFrameTime.h"
#include "Misc/Timecode.h"
#include "MovieSceneSection.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectBaseUtility.h"
#include "NamingTokenData.h"
#include "NamingTokens/TakeRecorderNamingTokensContext.h"
#include "Trace/TakeTrackRecordersTracing.h"

#if WITH_EDITOR
#include "AnimationRecorder.h"
#include "Logging/MessageLog.h"
#include "SequenceRecorderSettings.h"
#include "SequenceRecorderUtils.h"
#include "ObjectTools.h"
#include "Editor.h"
#else // WITH_EDITOR

#include "Features/RecordingFeatures.h"

#endif // WITH_EDITOR

#include UE_INLINE_GENERATED_CPP_BY_NAME(MovieSceneAnimationTrackRecorder)

#define LOCTEXT_NAMESPACE "MovieSceneAnimationTrackRecorder"

#if WITH_EDITOR
DEFINE_LOG_CATEGORY(AnimationSerialization);
#endif // WITH_EDITOR

DEFINE_LOG_CATEGORY_STATIC(LogAnimationTrackRecorder, Log, All);

namespace UE::AnimationTrackRecorder::Private
{

/** Returns true if the given section recording's underlying Animation Recorder exists and is still recording. */
static bool IsSectionRecorderRecording(const FSkeletalAnimationSectionRecording& InSectionRecording)
{
	if (!InSectionRecording.Recorder.IsValid())
	{
		return false;
	}

	const TSharedPtr<UE::AnimationRecording::IAnimationRecorder> Recorder = InSectionRecording.Recorder->GetRecorder();
	return Recorder.IsValid() && Recorder->InRecording();
}

// todo move to FTakeUtils?
static FGuid GetActorInSequence(AActor* InActor, UMovieScene* MovieScene)
{
#if WITH_EDITOR
	const FString ActorTargetName = InActor->GetActorLabel();
#else // WITH_EDITOR
	const FString ActorTargetName = InActor->GetName();
#endif // WITH_EDITOR

	for (int32 PossessableCount = 0; PossessableCount < MovieScene->GetPossessableCount(); ++PossessableCount)
	{
		const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(PossessableCount);
		if (Possessable.GetName() == ActorTargetName || Possessable.Tags.Contains(*ActorTargetName))
		{
			return Possessable.GetGuid();
		}
	}
	return FGuid();
}

/**
 * Returns the number of component-space bone transforms of the given component, following the leader pose
 * component where one is set, which is how the serializer header's bone tracks are enumerated. Returns 0 for an
 * invalid component.
 */
static int32 GetComponentSpaceTransformCount(const USkeletalMeshComponent* InComponent)
{
	if (!InComponent)
	{
		return 0;
	}

	if (const USkinnedMeshComponent* const LeaderPoseComponent = InComponent->LeaderPoseComponent.Get())
	{
		return LeaderPoseComponent->GetComponentSpaceTransforms().Num();
	}

	return InComponent->GetComponentSpaceTransforms().Num();
}

/**
 * Returns the skinned asset the given component's bone tracks are laid out against, following the leader pose
 * component where one is set. Returns null for an invalid component.
 */
static USkinnedAsset* GetRecordedSkinnedAsset(const USkeletalMeshComponent* InComponent)
{
	if (!InComponent)
	{
		return nullptr;
	}

	if (const USkinnedMeshComponent* const LeaderPoseComponent = InComponent->LeaderPoseComponent.Get())
	{
		return LeaderPoseComponent->GetSkinnedAsset();
	}

	return InComponent->GetSkeletalMeshAsset();
}

} // namespace UE::AnimationTrackRecorder::Private

bool FMovieSceneAnimationTrackRecorderFactory::CanRecordObject(UObject* InObjectToRecord) const
{
	if (InObjectToRecord->IsA<USkeletalMeshComponent>())
	{
		// A component without a valid skeletal mesh asset is accepted, because some actors do not assign the mesh until after the actor has spawned.
		// RecordSampleImpl will open the first animation section once a mesh is assigned.
		USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(InObjectToRecord);
		if (SkeletalMeshComponent)
		{
		#if !WITH_EDITOR

			if (const UE::RecordFeatures::IRecorderFeature* RecorderFeature = UE::RecordFeatures::FRecordingFeatures::GetRecorderFeature())
			{
				if (!RecorderFeature->ShouldRecordAnimationForComponent(SkeletalMeshComponent))
				{
					return false;
				}
			}

		#endif // !WITH_EDITOR

			return true;
		}
	}
	return false;
}

UMovieSceneTrackRecorder* FMovieSceneAnimationTrackRecorderFactory::CreateTrackRecorderForObject() const
{
	return NewObject<UMovieSceneAnimationTrackRecorder>();
}

UAnimSequence* UMovieSceneAnimationTrackRecorder::CreateAnimationAssetAndSequence(const AActor* Actor, const FDirectoryPath& AnimationDirectory)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::CreateAnimationAssetAndSequence);
	TStrongObjectPtr<USkeletalMeshComponent> StrongSkeletalMeshComponent = SkeletalMeshComponent.Pin();
	if (!StrongSkeletalMeshComponent.IsValid())
	{
		return nullptr;
	}

	USkeletalMesh* const SkeletalMesh = StrongSkeletalMeshComponent->GetSkeletalMeshAsset();
	USkeleton* const Skeleton = SkeletalMesh ? SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;

	// The Anim Sequence asset will have a specific skeleton assigned to it. Early-out if that skeleton is invalid. 
	if (!Skeleton)
	{
		UE_LOGF(LogAnimationTrackRecorder, Warning, "Cannot record animation for component '%ls' because it had no valid skeleton.", *GetNameSafe(StrongSkeletalMeshComponent.Get()));
		return nullptr;
	}

#if WITH_EDITOR
	FString AnimationAssetName = Actor->GetActorLabel();
#else // WITH_EDITOR
	FString AnimationAssetName = Actor->GetName();
#endif // WITH_EDITOR

	FString DirectoryPath = AnimationDirectory.Path;

#if WITH_EDITOR
	if (ULevelSequence* LeaderLevelSequence = OwningTakeRecorderSource->GetRootLevelSequence())
	{
		UTakeMetaData* AssetMetaData = LeaderLevelSequence->FindMetaData<UTakeMetaData>();

		UTakeRecorderNamingTokensContext* Context = NewObject<UTakeRecorderNamingTokensContext>();
		Context->Actor = Actor;

		UMovieSceneAnimationTrackRecorderSettings* AnimSettings = CastChecked<UMovieSceneAnimationTrackRecorderSettings>(Settings.Get());
		AnimationAssetName = AssetMetaData->GenerateAssetPath(AnimSettings->AnimationAssetName, Context);
		DirectoryPath = AssetMetaData->GenerateAssetPath(DirectoryPath, Context);
	}
#endif // WITH_EDITOR

	UAnimSequence* NewAnimSequence = TakesUtils::MakeNewAsset<UAnimSequence>(DirectoryPath, AnimationAssetName);
	if (NewAnimSequence)
	{
		NewAnimSequence->MarkPackageDirty();

		FAssetRegistryModule::AssetCreated(NewAnimSequence);

		// Assign the skeleton we're recording to the newly created Animation Sequence.
		NewAnimSequence->SetSkeleton(Skeleton);
	}

	return NewAnimSequence;
}

UMovieSceneSection* UMovieSceneAnimationTrackRecorder::GetMovieSceneSection() const
{
	// Must be the section currently recorded into, not the opening one, or SetSectionStartTimecode would drag the
	// opening section's start forward to the resume frame. Accessors wanting the opening section index it directly.
	if (SectionRecordings.Num() == 0)
	{
		return nullptr;
	}

	// Only report it while it is still open. A resume that cannot reopen a section leaves the one closed at the
	// pause as the most recent, and the base track recorder would then position that closed section at the
	// resume frame, inverting its range and misplacing its root motion on the transform track.
	const FSkeletalAnimationSectionRecording& LastSectionRecording = SectionRecordings.Last();
	const bool bIsOpen = LastSectionRecording.bIsRecording || !LastSectionRecording.ExclusiveEndFrame.IsSet();

	return bIsOpen ? Cast<UMovieSceneSection>(LastSectionRecording.Section.Get()) : nullptr;
}

UAnimSequence* UMovieSceneAnimationTrackRecorder::GetAnimSequence() const
{
	return SectionRecordings.Num() > 0 ? SectionRecordings[0].AnimSequence.Get() : nullptr;
}

USkeletalMesh* UMovieSceneAnimationTrackRecorder::GetSkeletalMesh() const
{
	return SectionRecordings.Num() > 0 ? SectionRecordings[0].SkeletalMesh.Get() : nullptr;
}

bool UMovieSceneAnimationTrackRecorder::RootWasRemoved() const
{
	return SectionRecordings.ContainsByPredicate([](const FSkeletalAnimationSectionRecording& SectionRecording) { return SectionRecording.bRootWasRemoved; });
}

const FTransform& UMovieSceneAnimationTrackRecorder::GetInitialRootTransform() const
{
	return SectionRecordings.Num() > 0 ? SectionRecordings[0].InitialRootTransform : FTransform::Identity;
}

int32 UMovieSceneAnimationTrackRecorder::GetActiveSectionRecordingIndex() const
{
	return SectionRecordings.IndexOfByPredicate([](const FSkeletalAnimationSectionRecording& SectionRecording) { return SectionRecording.bIsRecording; });
}

int32 UMovieSceneAnimationTrackRecorder::GetPendingSectionRecordingIndex() const
{
	if (SectionRecordings.Num() == 0)
	{
		return INDEX_NONE;
	}

	const FSkeletalAnimationSectionRecording& LastSectionRecording = SectionRecordings.Last();
	const bool bIsPending = !LastSectionRecording.bIsRecording && !LastSectionRecording.ExclusiveEndFrame.IsSet();

	return bIsPending ? SectionRecordings.Num() - 1 : INDEX_NONE;
}

FFrameNumber UMovieSceneAnimationTrackRecorder::ToDisplayFrame(FFrameNumber InTickFrame) const
{
	if (!MovieScene.IsValid())
	{
		return InTickFrame;
	}

	return FFrameRate::TransformTime(FFrameTime(InTickFrame), MovieScene->GetTickResolution(), MovieScene->GetDisplayRate()).FloorToFrame();
}

void UMovieSceneAnimationTrackRecorder::CreateTrackImpl()
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::CreateTrackImpl);
	if (MovieScene.IsValid())
	{
		if (TStrongObjectPtr<UObject> StrongObjectToRecord = ObjectToRecord.Pin())
		{
			AActor* Actor = nullptr;
			SkeletalMeshComponent = CastChecked<USkeletalMeshComponent>(StrongObjectToRecord.Get());
			Actor = SkeletalMeshComponent->GetOwner();

			ComponentTransform = SkeletalMeshComponent->GetComponentToWorld().GetRelativeTransform(Actor->GetTransform());
			ComponentTransformSource = SkeletalMeshComponent;

			// Create (or reset) the skeletal animation track for the component being recorded
			CreateAnimTrack();

			// If the component has a valid mesh asset, open the first animation section.
			// Otherwise, there is no skeleton to record, so the first section is deferred until a mesh is assigned.
			if (SkeletalMeshComponent->GetSkeletalMeshAsset())
			{
				CreateSectionRecording(FFrameNumber(0));
			}
			else
			{
				bFirstSectionDeferred = true;
			}

			UAnimSequence* const AnimSequence = GetAnimSequence();
			if (AnimSequence)
			{
				//If we are syncing to a timecode provider use that's frame rate as our frame rate since
				//otherwise use the displayrate.
				const TOptional<FQualifiedFrameTime> CurrentFrameTime = FApp::GetCurrentFrameTime();
				FFrameRate SampleRate = CurrentFrameTime.IsSet() ? CurrentFrameTime.GetValue().Rate : MovieScene->GetDisplayRate();

				FText Error;
				FString Name = SkeletalMeshComponent->GetName();
				FName SerializedType("Animation");
				FString FileName = FString::Printf(TEXT("%s_%s"), *(SerializedType.ToString()), *Name);

				float IntervalTime = SampleRate.AsDecimal() > 0.0f ? 1.0f / SampleRate.AsDecimal() : FAnimationRecordingSettings::DefaultSampleFrameRate.AsInterval();
				FAnimationFileHeader Header(SerializedType, ObjectGuid, IntervalTime);

				USkeleton* AnimSkeleton = AnimSequence->GetSkeleton();
				// add all frames

				const int32 BoneCount = UE::AnimationTrackRecorder::Private::GetComponentSpaceTransformCount(SkeletalMeshComponent.Get());
				for (int32 BoneIndex = 0; BoneIndex < BoneCount; ++BoneIndex)
				{
					// verify if this bone exists in skeleton
					const int32 BoneTreeIndex = AnimSkeleton->GetSkeletonBoneIndexFromMeshBoneIndex(
						SkeletalMeshComponent->LeaderPoseComponent != nullptr ?
						SkeletalMeshComponent->LeaderPoseComponent->GetSkinnedAsset() :
						SkeletalMeshComponent->GetSkinnedAsset(), BoneIndex);
					if (BoneTreeIndex != INDEX_NONE)
					{
						// add tracks for the bone existing
						FName BoneTreeName = AnimSkeleton->GetReferenceSkeleton().GetBoneName(BoneTreeIndex);
						Header.AddNewRawTrack(BoneTreeName);
					}
				}
				Header.ActorGuid = UE::AnimationTrackRecorder::Private::GetActorInSequence(Actor, MovieScene.Get());
				// ToDo: This should be assigned after the recording actually starts. Until it is, a section whose
				// start moved in StartSectionRecording disagrees with the frame LoadRecordedFile derives from this,
				// so a recovered take places the animation at frame 0 where the live take placed it at the first
				// sampled frame. The serializer writes its header once, at OpenForWrite, so correcting it means
				// deferring this open until the first Recorder has started.
				Header.StartTime = 0.f;

				if (!AnimationSerializer.OpenForWrite(FileName, Header, Error))
				{
				#if WITH_EDITOR
					//UE_LOGF(LogFrameTransport, Error, "Cannot open frame debugger cache %ls. Failed to create archive.", *InFilename);
					UE_LOGF(AnimationSerialization, Warning, "Error Opening Animation Sequencer File: Object '%ls' Error '%ls'", *(Name), *(Error.ToString()));
				#endif // WITH_EDITOR
				}
				bAnimationRecorderCreated = false;
			}
		}
	}
}

void UMovieSceneAnimationTrackRecorder::StopRecordingImpl()
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::StopRecordingImpl);
	AnimationSerializer.Close();

	const UMovieSceneSection* const Section = GetMovieSceneSection();
	StopSectionRecording(LastRecordedFrame.Get(Section ? Section->GetInclusiveStartFrame() : FFrameNumber(0)));

	// A section recording whose Recorder was initialized but never started is not the active one, so the stop above
	// passes over it, leaving its Recorder holding the component's original LOD and animation tick settings. Its end
	// frame is deliberately left unset so that it still finalizes as the empty single frame section a failed start
	// produces today.
	const int32 PendingSectionIndex = GetPendingSectionRecordingIndex();
	if (SectionRecordings.IsValidIndex(PendingSectionIndex))
	{
		FinishSectionRecorder(SectionRecordings[PendingSectionIndex]);
	}
}

EMovieSceneTrackRecorderPauseResult UMovieSceneAnimationTrackRecorder::PauseRecordingImpl(const FTimecode& InPauseTimecode, const FFrameNumber& InPauseFrame)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::PauseRecordingImpl);
	// The animation serializer is deliberately left open across the pause: only the opening section recording
	// uses it, and reopening it would truncate everything written before the pause.
	StopSectionRecording(InPauseFrame);

	// Never Finished: a section that had already stopped before the pause can still be reopened on resume, because
	// resuming over the mesh and skeleton it was recorded with is a continuation that bHandleSkeletonChanges does not gate.
	return EMovieSceneTrackRecorderPauseResult::ClosedSection;
}

void UMovieSceneAnimationTrackRecorder::ResumeRecordingImpl(const FTimecode& InResumeTimecode, const FFrameNumber& InResumeFrame)
{
	// The section is opened by the first sample after resuming rather than here, because the recorded component, which
	// may be a replacement, is not guaranteed to be recordable yet. That sample also sets PreviousSeconds, and a section
	// opened on a sample is not updated until the next one, so no delta spans the pause.
	bOpenSectionOnResume = true;
}

bool UMovieSceneAnimationTrackRecorder::HandleTargetReplacedOnResume(UObject* InNewObject)
{
	// Nothing else is vetted here. The replacement may not be registered or have a skeletal mesh yet, so RecordSampleImpl
	// re-checks all of that every sample (CanStartSectionRecording) and decides whether its mesh and skeleton may be
	// recorded (bHandleSkeletonChanges), against the section recordings rather than the replaced component.
	USkeletalMeshComponent* NewComponent = Cast<USkeletalMeshComponent>(InNewObject);
	if (!NewComponent)
	{
		return false;
	}

	SkeletalMeshComponent = NewComponent;

	// A recording that failed to start because the original target was already gone gets another chance with the replacement.
	bRecordingFailedToStart = false;

	return true;
}

void UMovieSceneAnimationTrackRecorder::FinalizeTrackImpl()
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::FinalizeTrackImpl);
	for (FSkeletalAnimationSectionRecording& SectionRecording : SectionRecordings)
	{
		UMovieSceneSkeletalAnimationSection* const Section = SectionRecording.Section.Get();
		if (!Section || !Section->HasStartFrame())
		{
			continue;
		}

		const UAnimSequence* const AnimSequence = SectionRecording.AnimSequence.Get();
		if (!AnimSequence)
		{
			continue;
		}

		// The base track recorder reactivates the first MovieScene section, but we need to for every section
		Section->SetIsActive(true);

		// If the recorded AnimSequence has a valid sequence length, use that to compute the end frame for the current Section.
		// Otherwise, fall back to using the EndFrame of the SectionRecording (which was set when it was closed).
		// These two values are likely to be the same, but in case one of the two is longer, take the min when
		// setting the exclusive end frame to avoid sections overlapping.
		const FFrameRate TickResolution = Section->GetTypedOuter<UMovieScene>()->GetTickResolution();
		const FFrameNumber StartFrame = Section->GetInclusiveStartFrame();

		const FFrameNumber AnimSequenceLength = (AnimSequence->GetPlayLength() * TickResolution).FloorToFrame();
		const FFrameNumber AnimSequenceEndFrame = StartFrame + AnimSequenceLength;

		const FFrameNumber SectionRecordingEndFrame = SectionRecording.ExclusiveEndFrame.Get(StartFrame + 1);

		const FFrameNumber EndFrame = (AnimSequenceLength.Value > 0) ? FMath::Min(AnimSequenceEndFrame, SectionRecordingEndFrame) : SectionRecordingEndFrame;
		Section->SetEndFrame(TRangeBound<FFrameNumber>::Exclusive(EndFrame));
	}

	// Remove a track that never created any sections.
	UMovieSceneSkeletalAnimationTrack* const Track = AnimTrack.Get();
	if (SectionRecordings.IsEmpty() && Track && Track->GetAllSections().IsEmpty() && MovieScene.IsValid())
	{
		MovieScene->RemoveTrack(*Track);
		AnimTrack.Reset();

		UE_LOGF(LogAnimationTrackRecorder, Log, "Removed empty animation track for component '%ls'.", *GetNameSafe(SkeletalMeshComponent.Get()));
	}

	FTrackRecorderSettings TrackRecorderSettings = OwningTakeRecorderSource->GetTrackRecorderSettings();
	if (TrackRecorderSettings.bSaveRecordedAssets)
	{
		for (FSkeletalAnimationSectionRecording& SectionRecording : SectionRecordings)
		{
			UAnimSequence* const AnimSequence = SectionRecording.AnimSequence.Get();
			if (!AnimSequence)
			{
				continue;
			}

		#if WITH_EDITOR
			TakesUtils::SaveAsset(AnimSequence, TrackRecorderSettings.bRecordToPossessable);
		#else // WITH_EDITOR

			if (UE::RecordFeatures::IRecorderFeature* RecorderFeature = UE::RecordFeatures::FRecordingFeatures::GetRecorderFeature())
			{
				const FString SlotName = AnimSequence->GetPackage()->GetPathName();
				if (RecorderFeature->SaveAnimationRecording(SectionRecording.Recorder, SlotName))
				{
					UE_LOGF(LogAnimation, Log, "Animation saved to: Saved/SaveGames/%ls.sav", *SlotName);
				}
			}

		#endif // WITH_EDITOR
		}
	}

#if WITH_EDITOR
	if (bRecordingFailedToStart)
	{
		FMessageLog TakeRecorderMessageLog("TakeRecorder");
		TakeRecorderMessageLog.Warning(FText::Format(
			LOCTEXT("AnimRecorderInitFailed", "Animation recorder failed to be created, possibly due to the target object no longer being valid. Binding: '{0}'."),
			FText::FromString(ObjectGuid.ToString())));
		TakeRecorderMessageLog.Notify(LOCTEXT("AnimRecorderInitFailedNotify", "Animation recording was skipped for one or more bindings."));
	}
#endif // WITH_EDITOR
}

void UMovieSceneAnimationTrackRecorder::CancelTrackImpl()
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::CancelTrackImpl);
	TArray<UObject*> AssetsToCleanUp;
	for (const FSkeletalAnimationSectionRecording& SectionRecording : SectionRecordings)
	{
		if (UAnimSequence* const AnimSequence = SectionRecording.AnimSequence.Get())
		{
			AssetsToCleanUp.Add(AnimSequence);
		}

		// CancelTrack() will remove any section created during CreateTrackImpl and the result of GetMovieSceneSection. This will remove the rest.
		UMovieSceneSkeletalAnimationSection* const Section = SectionRecording.Section.Get();
		if (Section && Section != GetMovieSceneSection())
		{
			if (UMovieSceneTrack* const Track = AnimTrack.Get())
			{
				Track->RemoveSection(*Section);
			}
		}
	}

	// Revisit this cleanup as it still needs to happen in runtime so will need to update this.
#if WITH_EDITOR
	if (GEditor && AssetsToCleanUp.Num() > 0)
	{
		ObjectTools::ForceDeleteObjects(AssetsToCleanUp, false);
	}
#endif // WITH_EDITOR
}

void UMovieSceneAnimationTrackRecorder::RecordSampleImpl(const FQualifiedFrameTime& CurrentTime)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::RecordSampleImpl);
	// The animation recorder does most of the work here
	//  Note we wait for first tick so that we can make sure all of the attach tracks are set up .
	float CurrentSeconds = CurrentTime.AsSeconds();

	const FFrameRate TickResolution = MovieScene.IsValid() ? MovieScene->GetTickResolution() : FFrameRate();
	const FFrameNumber CurrentFrame = CurrentTime.ConvertTo(TickResolution).FloorToFrame();
	LastRecordedFrame = CurrentFrame;

	// Set when this sample started the seeded section itself, which must not also be sampled until the next tick.
	bool bStartedSeededSectionThisSample = false;

	if (!bAnimationRecorderCreated && !bRecordingFailedToStart)
	{
		if (TStrongObjectPtr<UObject> StrongObjectToRecord = ObjectToRecord.Pin())
		{
			bAnimationRecorderCreated = true;
			SkeletalMeshComponent = CastChecked<USkeletalMeshComponent>(StrongObjectToRecord.Get());

			// After a resume the component may be a replacement, so starting the seeded section is left to the block
			// below, which checks that it still matches the component.
			if (!bOpenSectionOnResume)
			{
				bStartedSeededSectionThisSample = true;

				if (CanStartSectionRecording())
				{
					StartSectionRecording(CurrentFrame);
				}
			}
		}
		else
		{
			// Recorder failed to be created, possibly due to the target object no longer being valid.
			bRecordingFailedToStart = true;
		#if WITH_EDITOR
			UE_LOGF(AnimationSerialization, Warning, "Animation recorder failed to be created, possibly due to the target object no longer being valid.");
		#endif // WITH_EDITOR
		}
	}

	if (bAnimationRecorderCreated && !bStartedSeededSectionThisSample)
	{
		// Close the current section before sampling it if the recording can no longer produce valid data, which
		// covers the changes the Animation Recorder cannot detect for itself. This is unconditional because
		// bHandleSkeletonChanges governs whether a replacement section is opened below, not whether an invalid one
		// is closed.
		if (HasRecordingBecomeInvalid(CurrentFrame))
		{
			StopSectionRecording(CurrentFrame);
		}

		const int32 RecordingSectionIndex = GetActiveSectionRecordingIndex();
		if (SectionRecordings.IsValidIndex(RecordingSectionIndex))
		{
			FSkeletalAnimationSectionRecording& ActiveSectionRecording = SectionRecordings[RecordingSectionIndex];

			// The interface offers no guarantee that ticking a stopped Animation Recorder is safe.
			if (UE::AnimationTrackRecorder::Private::IsSectionRecorderRecording(ActiveSectionRecording))
			{
				const float DeltaTime = CurrentSeconds - PreviousSeconds;
				ActiveSectionRecording.Recorder->Update(DeltaTime);
			}

			// An Animation Recorder can stop itself while recording a frame, after which it silently discards every
			// later sample. Close the section so that its range matches the data that exists; the next sample will
			// open a new one if the component becomes recordable again.
			if (!UE::AnimationTrackRecorder::Private::IsSectionRecorderRecording(ActiveSectionRecording))
			{
				UE_LOGF(LogAnimationTrackRecorder, Log,
					"Animation Recorder for component '%ls' stopped recording at display frame %d (tick frame %d). Closing the current animation section.",
					*GetNameSafe(SkeletalMeshComponent.Get()), ToDisplayFrame(CurrentFrame).Value, CurrentFrame.Value);

				StopSectionRecording(CurrentFrame);
			}
		}
		else if (CanStartSectionRecording())
		{
			// A section whose Recorder never started keeps its section and AnimSequence so that a retry reuses them,
			// rather than registering another asset on every sample for as long as the start keeps failing. An
			// AnimSequence is bound to the skeleton it was created with, so it is only reusable while that holds.
			const int32 PendingSectionIndex = GetPendingSectionRecordingIndex();

			bool bReusePendingSectionRecording = false;
			if (SectionRecordings.IsValidIndex(PendingSectionIndex))
			{
				FSkeletalAnimationSectionRecording& PendingSectionRecording = SectionRecordings[PendingSectionIndex];
				const UAnimSequence* const PendingAnimSequence = PendingSectionRecording.AnimSequence.Get();
				bReusePendingSectionRecording = PendingAnimSequence && PendingAnimSequence->GetSkeleton() == GetRecordedComponentSkeleton();

				if (!bReusePendingSectionRecording)
				{
					// Close the pending section out so that it stops blocking new ones, finishing its Recorder so that
					// the component's LOD and tick overrides are restored rather than inherited by the next Init. It
					// finalizes as an empty single frame section, which is what a failed start already produces today.
					FinishSectionRecorder(PendingSectionRecording);

					const FFrameNumber PendingStartFrame = PendingSectionRecording.Section.IsValid() ? PendingSectionRecording.Section->GetInclusiveStartFrame() : FFrameNumber(0);
					PendingSectionRecording.ExclusiveEndFrame = PendingStartFrame + 1;
				}
			}

			UMovieSceneAnimationTrackRecorderSettings* AnimSettings = CastChecked<UMovieSceneAnimationTrackRecorderSettings>(Settings.Get());

			// Only creating another section produces another AnimSequence, which is what bHandleSkeletonChanges
			// governs, so it gates sections beyond the first rather than every section. Retrying a start that never
			// produced an AnimSequence of its own does not need gating at all, and neither does opening the first
			// one when the section CreateTrackImpl seeds was never created. The first section after a resume is
			// gated only when the mesh or skeleton changed across the pause, as a pause alone is not a
			// skeleton change.
			const bool bCanCreateSectionRecording = SectionRecordings.IsEmpty()
				|| AnimSettings->bHandleSkeletonChanges
				|| (bOpenSectionOnResume && MatchesLastSectionRecording(SkeletalMeshComponent->GetSkeletalMeshAsset(), GetRecordedComponentSkeleton()));

			if (bReusePendingSectionRecording || (bCanCreateSectionRecording && CreateSectionRecording(CurrentFrame)))
			{
				StartSectionRecording(CurrentFrame);
			}
		}
	}

	PreviousSeconds = CurrentSeconds;

	if (SkeletalMeshComponent.IsValid() && GetActiveSectionRecordingIndex() != INDEX_NONE)
	{
		// re-force updates on as gameplay can sometimes turn these back off!
		SkeletalMeshComponent->bEnableUpdateRateOptimizations = false;
		SkeletalMeshComponent->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
	}
}

bool UMovieSceneAnimationTrackRecorder::CreateSectionRecording(FFrameNumber InStartFrame)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::CreateSectionRecording);
	if (!MovieScene.IsValid() || !AnimTrack.IsValid() || !SkeletalMeshComponent.IsValid())
	{
		return false;
	}

	if (GetPendingSectionRecordingIndex() != INDEX_NONE)
	{
		return false;
	}

	AActor* const Actor = SkeletalMeshComponent->GetOwner();
	if (!Actor)
	{
		return false;
	}

	UMovieSceneAnimationTrackRecorderSettings* TrackRecorderSettings = CastChecked<UMovieSceneAnimationTrackRecorderSettings>(Settings.Get());

	// Build an asset path to record our new animation asset to.
	FDirectoryPath AnimationDirectory;
	AnimationDirectory.Path = FPackageName::GetLongPackagePath(MovieScene->GetOutermost()->GetPathName());
	if (TrackRecorderSettings->AnimationSubDirectory.Len())
	{
		AnimationDirectory.Path /= TrackRecorderSettings->AnimationSubDirectory;
	}

	UAnimSequence* AnimSequence = CreateAnimationAssetAndSequence(Actor, AnimationDirectory);
	if (!AnimSequence)
	{
		return false;
	}

	const int32 RowIndex = 0;
	UMovieSceneSkeletalAnimationSection* const NewSection = Cast<UMovieSceneSkeletalAnimationSection>(AnimTrack->AddNewAnimationOnRow(InStartFrame, AnimSequence, RowIndex));
	if (!NewSection)
	{
		UE_LOGF(LogAnimationTrackRecorder, Warning, "Failed to add an animation section for component '%ls'.", *GetNameSafe(SkeletalMeshComponent.Get()));
		return false;
	}

	NewSection->Params.bForceCustomMode = true;
	NewSection->SetRange(TRange<FFrameNumber>(InStartFrame, InStartFrame + 1));

	FSkeletalAnimationSectionRecording& SectionRecording = SectionRecordings.AddDefaulted_GetRef();
	SectionRecording.AnimSequence = AnimSequence;
	SectionRecording.Section = NewSection;
	SectionRecording.SkeletalMesh = SkeletalMeshComponent->GetSkeletalMeshAsset();

	// The base track recorder deactivates the first MovieScene section, but we need to for every section
	NewSection->SetIsActive(false);
	NewSection->TimecodeSource = StartTimecode;

	return true;
}

void UMovieSceneAnimationTrackRecorder::StartSectionRecording(FFrameNumber InStartFrame)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::StartSectionRecording);
	if (SectionRecordings.Num() == 0)
	{
		return;
	}

	// Get the most recently added Section Recording, which should have a valid AnimSequence, but should not be recording yet
	FSkeletalAnimationSectionRecording& SectionRecording = SectionRecordings.Last();
	if (SectionRecording.bIsRecording || !MovieScene.IsValid() || !SectionRecording.AnimSequence.IsValid() || !SkeletalMeshComponent.IsValid())
	{
		return;
	}

	// A previous attempt leaves behind an instance that has already cached and overridden the component's LOD and
	// tick settings, and only finishing it restores those originals, so it cannot simply be replaced.
	if (SectionRecording.Recorder.IsValid())
	{
		FinishSectionRecorder(SectionRecording);

		SectionRecording.Recorder.Reset();
	}

	// The section was ranged when it was created, which is before recording actually begins: frame 0 for the opening
	// section, and an earlier sample for one whose start is being retried. Only ever move it later, so that a section
	// can never be pulled in front of the range it was created with. The timecode it carries belongs to the frame it
	// was created at, so that has to move with the range, sampled live as the take recorder samples it for the
	// opening section.
	// A deferred first section is created at the frame it starts at, so its range never moves, but the timecode it was given is the
	// take's start and would shift it back there when Sequencer synchronizes source timecodes.
	const bool bMovesSectionStart = SectionRecording.Section.IsValid() && InStartFrame > SectionRecording.Section->GetInclusiveStartFrame();
	if (bMovesSectionStart)
	{
		SectionRecording.Section->SetRange(TRange<FFrameNumber>(InStartFrame, InStartFrame + 1));
	}

	if (SectionRecording.Section.IsValid() && (bMovesSectionStart || bFirstSectionDeferred))
	{
		if (const TOptional<FQualifiedFrameTime> CurrentFrameTime = FApp::GetCurrentFrameTime())
		{
			SectionRecording.Section->TimecodeSource = FMovieSceneTimecodeSource(CurrentFrameTime->ToTimecode());
		}
	}

	USceneComponent* RootComponent = SkeletalMeshComponent->GetOwner() ? SkeletalMeshComponent->GetOwner()->GetRootComponent() : nullptr;
	USceneComponent* AttachParent = RootComponent ? RootComponent->GetAttachParent() : nullptr;

	UMovieSceneAnimationTrackRecorderSettings* AnimSettings = CastChecked<UMovieSceneAnimationTrackRecorderSettings>(Settings.Get());
	// In Sequence Recorder this would be done via checking if the component was dynamically created, due to changes in how the take recorder handles this, it no longer
	// possible so it seems if it's native do root, otherwise use the setting
	// we what we did on the track recorder since later we need to actually remove the root and transfer to the transform track if needed.
	bool bRootWasRemoved = SkeletalMeshComponent->CreationMethod != EComponentCreationMethod::Native ? false : AnimSettings->bRemoveRootAnimation;

	// If not removing root we also don't record in world space ( not totally sure if it matters but matching up with Sequence Recorder)
	bool bRecordInWorldSpace = bRootWasRemoved == false ? false : true;

	FTrackRecorderSettings TrackRecorderSettings;
	if (OwningTakeRecorderSource)
	{
		TrackRecorderSettings = OwningTakeRecorderSource->GetTrackRecorderSettings();
	}

	if (bRecordInWorldSpace && AttachParent && OwningTakeRecorderSource)
	{
		// We capture world space transforms for actors if they're attached, but we're not recording the attachment parent
		bRecordInWorldSpace = !OwningTakeRecorderSource->IsOtherActorBeingRecorded(AttachParent->GetOwner());

		// When the attach parent IS being recorded, the parent's recording owns all world-space
		// movement and this mesh's pose belongs entirely in the bone track. Stripping the root
		// bone here would eat any anim BP root-bone contribution (e.g. an idle pose that rotates
		// the root). bRemoveRootAnimation is only meaningful paired with world-space recording;
		// keep them flipped together.
		if (!bRecordInWorldSpace)
		{
			bRootWasRemoved = false;
		}
	}

	SectionRecording.bRootWasRemoved = bRootWasRemoved;

	FFrameRate SampleRate = MovieScene->GetDisplayRate();

	//Set this up here so we know that it's parent sources have also been added so we record in the correct space
	FAnimationRecordingSettings RecordingSettings;
	// Each section records into a new asset, do not transact its intermediate animation data.
	RecordingSettings.bTransactRecording = false;
	RecordingSettings.SampleFrameRate = SampleRate;
	RecordingSettings.InterpMode = AnimSettings->InterpMode;
	RecordingSettings.TangentMode = AnimSettings->TangentMode;
	RecordingSettings.bSetRetargetSourceAsset = AnimSettings->bSetRetargetSourceAsset;
	RecordingSettings.Length = 0;
	RecordingSettings.bRecordInWorldSpace = bRecordInWorldSpace;
	RecordingSettings.bRemoveRootAnimation = bRootWasRemoved;
	RecordingSettings.bCheckDeltaTimeAtBeginning = false;
	RecordingSettings.IncludeAnimationNames = TrackRecorderSettings.IncludeAnimationNames;
	RecordingSettings.ExcludeAnimationNames = TrackRecorderSettings.ExcludeAnimationNames;

#if WITH_EDITOR
	SectionRecording.Recorder = MakeShared<FAnimRecorderInstance>();
#else // WITH_EDITOR

	// Purposefully only looking for the Recording Provider at runtime as we currently do not want to
	// swap out recorders during an editor recording.
	if (UE::RecordFeatures::IRecorderFeature* RecorderFeature = UE::RecordFeatures::FRecordingFeatures::GetRecorderFeature())
	{
		SectionRecording.Recorder = RecorderFeature->MakeAnimationRecorderInstance();
		check(SectionRecording.Recorder.IsValid());
	}

#endif // WITH_EDITOR

	if (!SectionRecording.Recorder.IsValid())
	{
		return;
	}

	// Only the first section recording supports the serializer. Its frames carry no timestamps or section boundaries, so frames from a
	// later section, whether opened by a skeleton change, a recorder stopping itself or a resume, would load as if contiguous with the
	// first. Later sections therefore skip the serializer, and a recovered take only contains the first section's animation.
	// @todo: Known limitation. Give each section recording its own serialized file, starting at its section's start, so that recovery
	// restores every section. The serializer is only opened in CreateTrackImpl, so a first section opened later because the component
	// had no skeletal mesh then has nothing to write to.
	FAnimationSerializer* const SectionSerializer = (SectionRecordings.Num() == 1 && AnimationSerializer.IsOpen()) ? &AnimationSerializer : nullptr;

	SectionRecording.Recorder->Init(SkeletalMeshComponent.Get(), SectionRecording.AnimSequence.Get(), SectionSerializer, RecordingSettings);
	SectionRecording.Recorder->BeginRecording();

	USkeletalMesh* const SkelMesh = SkeletalMeshComponent->GetSkeletalMeshAsset();
	const USkeleton* const Skeleton = SkelMesh ? SkelMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;

	// Capture the skeletal mesh the Animation Recorder actually bound to rather than the one the section was created
	// with, because a retry can happen several samples later and HasRecordingBecomeInvalid compares against this to
	// decide whether the section can still be recorded into.
	SectionRecording.SkeletalMesh = SkelMesh;
	SectionRecording.SkinnedAsset = UE::AnimationTrackRecorder::Private::GetRecordedSkinnedAsset(SkeletalMeshComponent.Get());

	// The transform captured at CreateTrack predates whatever assigned the mesh, which often moves the component as well, so a
	// deferred first section refreshes it.
	if (bFirstSectionDeferred && SkeletalMeshComponent == ComponentTransformSource)
	{
		if (const AActor* const Owner = SkeletalMeshComponent->GetOwner())
		{
			ComponentTransform = SkeletalMeshComponent->GetComponentToWorld().GetRelativeTransform(Owner->GetTransform());
		}
	}

	// The opening section keeps the transform captured at CreateTrack, before any countdown, unless the component was replaced before
	// it started. A replaced component, or a later section, has its transform captured from the component it binds to.
	if (SectionRecordings.Num() == 1 && SkeletalMeshComponent == ComponentTransformSource)
	{
		SectionRecording.ComponentTransform = ComponentTransform;
	}
	else if (const AActor* const Owner = SkeletalMeshComponent->GetOwner())
	{
		SectionRecording.ComponentTransform = SkeletalMeshComponent->GetComponentToWorld().GetRelativeTransform(Owner->GetTransform());
	}

	const FFrameNumber StartFrame = SectionRecording.Section.IsValid() ? SectionRecording.Section->GetInclusiveStartFrame() : FFrameNumber(0);

	// BeginRecording cannot be relied on to report failure. The editor implementation always returns true because
	// the recorder it wraps starts without a result. Ask the recorder whether it is recording instead, which holds
	// for every implementation.
	SectionRecording.bIsRecording = UE::AnimationTrackRecorder::Private::IsSectionRecorderRecording(SectionRecording);
	if (!SectionRecording.bIsRecording)
	{
		UE_LOGF(LogAnimationTrackRecorder, Warning,
			"Animation Recorder for component '%ls' failed to start at display frame %d (tick frame %d): skeletal mesh='%ls' skeleton='%ls'. A later sample will retry.",
			*GetNameSafe(SkeletalMeshComponent.Get()), ToDisplayFrame(StartFrame).Value, StartFrame.Value,
			*GetPathNameSafe(SkelMesh), *GetPathNameSafe(Skeleton));

		return;
	}

	// The section after a resume is open, so what comes next is an ordinary skeleton change again.
	bOpenSectionOnResume = false;
	bFirstSectionDeferred = false;

	UE_LOGF(LogAnimationTrackRecorder, Log, "Created animation section %d for component '%ls' at display frame %d (tick frame %d): skeletal mesh='%ls' skeleton='%ls'",
		SectionRecordings.Num() - 1, *GetNameSafe(SkeletalMeshComponent.Get()),
		ToDisplayFrame(StartFrame).Value, StartFrame.Value,
		*GetPathNameSafe(SkelMesh), *GetPathNameSafe(Skeleton));
}

void UMovieSceneAnimationTrackRecorder::StopSectionRecording(FFrameNumber InEndFrame)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::StopSectionRecording);
	const int32 SectionIndex = GetActiveSectionRecordingIndex();
	if (SectionIndex == INDEX_NONE)
	{
		return;
	}

	FSkeletalAnimationSectionRecording& SectionRecording = SectionRecordings[SectionIndex];
	FinishSectionRecorder(SectionRecording);

	// The end frame is only meaningful once it is past the start; a section cut on the tick it opened
	// keeps the seed range so the section stays valid.
	const FFrameNumber StartFrame = SectionRecording.Section.IsValid() ? SectionRecording.Section->GetInclusiveStartFrame() : FFrameNumber(0);
	SectionRecording.ExclusiveEndFrame = FMath::Max(InEndFrame, StartFrame + 1);
	SectionRecording.bIsRecording = false;
}

void UMovieSceneAnimationTrackRecorder::FinishSectionRecorder(FSkeletalAnimationSectionRecording& SectionRecording)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::FinishSectionRecorder);
	// Finishing is what restores the component's LOD and animation tick overrides that Init cached. Skipping it leaks those onto a live component.
	if (!SectionRecording.Recorder.IsValid())
	{
		return;
	}

	if (TSharedPtr<UE::AnimationRecording::IAnimationRecorder> Recorder = SectionRecording.Recorder->GetRecorder())
	{
		SectionRecording.InitialRootTransform = Recorder->GetInitialRootTransform();
	}

	// Legacy Animation Recorder allowed recording into an animation asset directly and not creating an movie section
	const bool bShowAnimationAssetCreatedToast = false;
	SectionRecording.Recorder->FinishRecording(bShowAnimationAssetCreatedToast);
}

const USkeleton* UMovieSceneAnimationTrackRecorder::GetRecordedComponentSkeleton() const
{
	const USkeletalMesh* const SkelMesh = SkeletalMeshComponent.IsValid() ? SkeletalMeshComponent->GetSkeletalMeshAsset() : nullptr;
	return SkelMesh ? SkelMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;
}

bool UMovieSceneAnimationTrackRecorder::MatchesLastSectionRecording(const USkeletalMesh* InSkeletalMesh, const USkeleton* InSkeleton) const
{
	if (SectionRecordings.IsEmpty())
	{
		return true;
	}

	const FSkeletalAnimationSectionRecording& LastSectionRecording = SectionRecordings.Last();
	const UAnimSequence* const LastAnimSequence = LastSectionRecording.AnimSequence.Get();

	return LastAnimSequence
		&& LastSectionRecording.SkeletalMesh == InSkeletalMesh
		&& LastAnimSequence->GetSkeleton() == InSkeleton;
}

bool UMovieSceneAnimationTrackRecorder::CanStartSectionRecording() const
{
	if (!SkeletalMeshComponent.IsValid() || !GetRecordedComponentSkeleton())
	{
		return false;
	}

	// An unregistered component, typically one that has been disabled, still reports its skeletal mesh and so starts
	// recording successfully, but has no pose to sample. Opening a section over it would fill the window with static
	// frames where the recording is meant to have a gap.
	return SkeletalMeshComponent->IsRegistered();
}

bool UMovieSceneAnimationTrackRecorder::HasRecordingBecomeInvalid(FFrameNumber InCurrentFrame) const
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::HasRecordingBecomeInvalid);
	// Early-out if there is no active section recording to avoid unnecessarily checking for skeleton changes
	const int32 SectionIndex = GetActiveSectionRecordingIndex();
	if (SectionIndex == INDEX_NONE)
	{
		return false;
	}

	if (!SkeletalMeshComponent.IsValid())
	{
		UE_LOGF(LogAnimationTrackRecorder, Log, "Component became invalid at display frame %d (tick frame %d). Closing the current animation section.",
			ToDisplayFrame(InCurrentFrame).Value, InCurrentFrame.Value);
		return true;
	}

	// Mirrors CanStartSectionRecording: an unregistered component has no pose to sample, so an open section has to
	// close for the same reason a new one would not be opened over it. A component that keeps its bone count across
	// the unregister, which a leader pose follower does, never trips the Recorder's own check.
	if (!SkeletalMeshComponent->IsRegistered())
	{
		UE_LOGF(LogAnimationTrackRecorder, Log,
			"Component '%ls' was unregistered at display frame %d (tick frame %d). Closing the current animation section.",
			*GetNameSafe(SkeletalMeshComponent.Get()), ToDisplayFrame(InCurrentFrame).Value, InCurrentFrame.Value);

		return true;
	}

	const FSkeletalAnimationSectionRecording& ActiveSectionRecording = SectionRecordings[SectionIndex];

	// Check if the skeletal mesh has changed from the one being actively recorded
	const USkeletalMesh* const CurrentSkelMesh = SkeletalMeshComponent->GetSkeletalMeshAsset();
	if (ActiveSectionRecording.SkeletalMesh != CurrentSkelMesh)
	{
		UE_LOGF(LogAnimationTrackRecorder, Log,
			"Component '%ls' changed skeletal mesh at display frame %d (tick frame %d): '%ls' -> '%ls'. Closing the current animation section.",
			*GetNameSafe(SkeletalMeshComponent.Get()), ToDisplayFrame(InCurrentFrame).Value, InCurrentFrame.Value,
			*GetPathNameSafe(ActiveSectionRecording.SkeletalMesh.Get()), *GetPathNameSafe(CurrentSkelMesh));

		return true;
	}

	// Check if the skeleton has changed from the one being actively recorded
	const USkeleton* const CurrentSkeleton = GetRecordedComponentSkeleton();
	const USkeleton* const RecordedSkeleton = ActiveSectionRecording.AnimSequence.IsValid() ? ActiveSectionRecording.AnimSequence->GetSkeleton() : nullptr;

	if (RecordedSkeleton != CurrentSkeleton)
	{
		UE_LOGF(LogAnimationTrackRecorder, Log, "Component '%ls' changed skeleton at display frame %d (tick frame %d): '%ls' -> '%ls'. Closing the current animation section.",
			*GetNameSafe(SkeletalMeshComponent.Get()), ToDisplayFrame(InCurrentFrame).Value, InCurrentFrame.Value,
			*GetPathNameSafe(RecordedSkeleton), *GetPathNameSafe(CurrentSkeleton));

		return true;
	}

	// A bone count change is deliberately left to the Recorder rather than pre-empted here. The Recorder compares
	// against the previous tick and stops on a frame boundary of its own accounting, which finalizes the
	// AnimSequence with every frame it captured. Closing the section first instead discards the frames it had not
	// yet committed. The Recorder's stop is picked up by the reactive check in RecordSampleImpl.
	return false;
}

void UMovieSceneAnimationTrackRecorder::CreateAnimTrack()
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::CreateAnimTrack);
	UMovieSceneAnimationTrackRecorderSettings* AnimSettings = CastChecked<UMovieSceneAnimationTrackRecorderSettings>(Settings.Get());

	// Find or create the track up front: every recorded section is added to this one track.
	UMovieSceneSkeletalAnimationTrack* Track = MovieScene->FindTrack<UMovieSceneSkeletalAnimationTrack>(ObjectGuid);
	if (!Track)
	{
		Track = MovieScene->AddTrack<UMovieSceneSkeletalAnimationTrack>(ObjectGuid);
	}
	else
	{
		Track->RemoveAllAnimationData();
	}

	AnimTrack = Track;

#if WITH_EDITOR
	if (Track)
	{
		FText AnimationTrackDisplayName = AnimSettings->AnimationTrackName;
		if (const ULevelSequence* LeaderLevelSequence = OwningTakeRecorderSource->GetRootLevelSequence())
		{
			const UTakeMetaData* AssetMetaData = LeaderLevelSequence->FindMetaData<UTakeMetaData>();

			UTakeRecorderNamingTokensContext* Context = NewObject<UTakeRecorderNamingTokensContext>();

			if (USkeletalMeshComponent* Component = SkeletalMeshComponent.Get())
			{
				Context->Actor = Component->GetOwner();
			}

			AnimationTrackDisplayName = FText::FromString(AssetMetaData->GenerateAssetPath(AnimationTrackDisplayName.ToString(), Context));
		}

		Track->SetDisplayName(AnimationTrackDisplayName);
	}
#endif // WITH_EDITOR
}

void UMovieSceneAnimationTrackRecorder::RemoveRootMotion()
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::RemoveRootMotion);
	for (const FSkeletalAnimationSectionRecording& SectionRecording : SectionRecordings)
	{
		// A section that kept its root bone plays its own root motion, which root lock would discard.
		if (!SectionRecording.bRootWasRemoved)
		{
			continue;
		}

		if (UAnimSequence* const AnimSequence = SectionRecording.AnimSequence.Get())
		{
			// Remove Root Motion by forcing the root lock on for now (which prevents the motion at evaluation time)
			// In addition to set it to root lock we need to make sure it's to be zero'd since
			//	in all cases we expect the transform track to store either the absolute or relative transform for that skelmesh.
			AnimSequence->bForceRootLock = true;
			AnimSequence->RootMotionRootLock = ERootMotionRootLock::Zero;
		}
	}
}

void UMovieSceneAnimationTrackRecorder::ProcessRecordedTimes(const FString& HoursName, const FString& MinutesName, const FString& SecondsName, const FString& FramesName, const FString& SubFramesName, const FString& SlateName, const FString& Slate)
{
	FProcessRecordedTimeParams Params{
		 .HoursName = HoursName,
		 .MinutesName = MinutesName,
		 .SecondsName = SecondsName,
		 .FramesName = FramesName,
		 .SubFramesName = SubFramesName,
		 .SlateName = SlateName,
		 .Slate = Slate,
	};
	ProcessRecordedTimes(Params);
}
void UMovieSceneAnimationTrackRecorder::ProcessRecordedTimes(const FProcessRecordedTimeParams& InParams)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::ProcessRecordedTimes);
	UMovieSceneAnimationTrackRecorderSettings* AnimSettings = CastChecked<UMovieSceneAnimationTrackRecorderSettings>(Settings.Get());

	// Each section carries its own recorded times, so each needs its own timecode pass.
	for (const FSkeletalAnimationSectionRecording& SectionRecording : SectionRecordings)
	{
		if (SectionRecording.Recorder.IsValid())
		{
			SectionRecording.Recorder->ProcessRecordedTimes(SectionRecording.AnimSequence.Get(), SkeletalMeshComponent.Get(), AnimSettings->TimecodeBoneMethod, InParams);
		}
	}
}

bool UMovieSceneAnimationTrackRecorder::LoadRecordedFile(const FString& FileName, UMovieScene *InMovieScene, TMap<FGuid, AActor*>& ActorGuidToActorMap,  TFunction<void()> InCompletionCallback)
{
	UE_SCOPED_TAKETRACKRECORDERS_TRACE(UMovieSceneAnimationTrackRecorder::LoadRecordedFile);
	bool bFileExists = AnimationSerializer.DoesFileExist(FileName);
	if (bFileExists)
	{
		FText Error;
		FAnimationFileHeader Header;

		if (AnimationSerializer.OpenForRead(FileName, Header, Error))
		{
			AnimationSerializer.GetDataRanges([this, InMovieScene, FileName, Header, ActorGuidToActorMap, InCompletionCallback](uint64 InMinFrameId, uint64 InMaxFrameId)
			{
				auto OnReadComplete = [this, InMovieScene, FileName, Header, ActorGuidToActorMap, InCompletionCallback]()
				{
					TArray<FAnimationSerializedFrame> &InFrames = AnimationSerializer.ResultData;
					if (InFrames.Num() > 0)
					{

						UMovieSceneSkeletalAnimationTrack* LoadedAnimTrack = InMovieScene->FindTrack<UMovieSceneSkeletalAnimationTrack>(Header.Guid);
						if (!LoadedAnimTrack)
						{
							LoadedAnimTrack = InMovieScene->AddTrack<UMovieSceneSkeletalAnimationTrack>(Header.Guid);
						}
						else
						{
							LoadedAnimTrack->RemoveAllAnimationData();
						}
						if (LoadedAnimTrack)
						{
							AActor*const*  Actors = ActorGuidToActorMap.Find(Header.ActorGuid);
							if (Actors &&  Actors[0]->FindComponentByClass<USkeletalMeshComponent>())
							{
								const AActor* Actor = Actors[0];
								ObjectToRecord = Actor->FindComponentByClass<USkeletalMeshComponent>();
								MovieScene = InMovieScene;
								SkeletalMeshComponent = CastChecked<USkeletalMeshComponent>(ObjectToRecord.Get());

								ComponentTransform = SkeletalMeshComponent->GetComponentToWorld().GetRelativeTransform(Actor->GetTransform());

								FString PathToRecordTo = FPackageName::GetLongPackagePath(MovieScene->GetOutermost()->GetPathName());
								FString BaseName = MovieScene->GetName();
								FDirectoryPath AnimationDirectory;
								AnimationDirectory.Path = PathToRecordTo;

								UAnimSequence* AnimSequence = CreateAnimationAssetAndSequence(Actor, AnimationDirectory);
								if (!AnimSequence)
								{
									AnimationSerializer.Close();
									InCompletionCallback();
									return;
								}

								// Recording the curve data is only possible at editor time and not at runtime. As this is part of a load,
								// which is not going to be something that will be supported at runtime, for now this can simply be guarded.
							#if WITH_EDITOR
								AnimSequence->DeleteNotifyTrackData();

								IAnimationDataController& Controller = AnimSequence->GetController();
								{
									IAnimationDataController::FScopedBracket ScopedBracket(Controller, LOCTEXT("LoadRecordedFile_Bracket", "Loading recorded animation file"));
									Controller.InitializeModel();
									Controller.ResetModel();

									const float FloatDenominator = 1000.0f;
									const float Numerator = FloatDenominator / Header.IntervalTime;
									const FFrameRate FrameRate(Numerator, FloatDenominator);
									Controller.SetFrameRate(FrameRate);

									int32 MaxNumberOfKeys = 0;
									for (int32 TrackIndex = 0; TrackIndex < Header.AnimationTrackNames.Num(); ++TrackIndex)
									{
										Controller.AddBoneCurve(Header.AnimationTrackNames[TrackIndex]);

										TArray<FVector3f> PosKeys;
										TArray<FQuat4f> RotKeys;
										TArray<FVector3f> ScaleKeys;

										// Generate key arrays
										for (const FAnimationSerializedFrame& SerializedFrame : InFrames)
										{
											const FSerializedAnimation& Frame = SerializedFrame.Frame;
											PosKeys.Add(FVector3f(Frame.AnimationData[TrackIndex].PosKey));
											RotKeys.Add(FQuat4f(Frame.AnimationData[TrackIndex].RotKey));
											ScaleKeys.Add(FVector3f(Frame.AnimationData[TrackIndex].ScaleKey));
										}

										MaxNumberOfKeys = FMath::Max(MaxNumberOfKeys, PosKeys.Num());
										MaxNumberOfKeys = FMath::Max(MaxNumberOfKeys, RotKeys.Num());
										MaxNumberOfKeys = FMath::Max(MaxNumberOfKeys, ScaleKeys.Num());

										Controller.SetBoneTrackKeys(Header.AnimationTrackNames[TrackIndex], PosKeys, RotKeys, ScaleKeys);
									}

									const FFrameNumber FrameNumber = FrameRate.AsFrameNumber((MaxNumberOfKeys > 1) ? (MaxNumberOfKeys - 1) * Header.IntervalTime : FrameRate.AsInterval());
									Controller.SetNumberOfFrames(FrameNumber);

									Controller.NotifyPopulated();
								}
							#endif // WITH_EDITOR

								AnimSequence->MarkPackageDirty();
								FFrameRate TickResolution = InMovieScene->GetTickResolution();;

								// save the package to disk, for convenience and so we can run this in standalone mod
								UPackage* const Package = AnimSequence->GetOutermost();
								FString const PackageName = Package->GetName();
								FString const PackageFileName = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
								FSavePackageArgs SaveArgs;
								SaveArgs.TopLevelFlags = RF_Standalone;
								SaveArgs.SaveFlags = SAVE_NoError;
								UPackage::SavePackage(Package, nullptr, *PackageFileName, SaveArgs);


								FFrameNumber SequenceLength = (AnimSequence->GetPlayLength() * TickResolution).FloorToFrame();
								FFrameNumber StartFrame = (Header.StartTime * TickResolution).FloorToFrame();
								LoadedAnimTrack->AddNewAnimation(StartFrame, AnimSequence);
								UMovieSceneSkeletalAnimationSection* const LoadedSection = Cast<UMovieSceneSkeletalAnimationSection>(LoadedAnimTrack->GetAllSections()[0]);
								LoadedSection->SetEndFrame(TRangeBound<FFrameNumber>::Exclusive(LoadedSection->GetInclusiveStartFrame() + SequenceLength));

								// The anim sequence was already created above, so we manually add a new section recording (the first and only) instead of calling CreateSectionRecording
								AnimTrack = LoadedAnimTrack;
								SectionRecordings.Reset();
								FSkeletalAnimationSectionRecording& LoadedSectionRecording = SectionRecordings.AddDefaulted_GetRef();
								LoadedSectionRecording.AnimSequence = AnimSequence;
								LoadedSectionRecording.Section = LoadedSection;
								LoadedSectionRecording.SkeletalMesh = SkeletalMeshComponent->GetSkeletalMeshAsset();
								// The serialized data does not record whether the root was removed, so a recovered take assumes it was, as it always has.
								LoadedSectionRecording.bRootWasRemoved = true;
								LoadedSectionRecording.ExclusiveEndFrame = StartFrame + SequenceLength;
							}
						}
					}
					AnimationSerializer.Close();
					InCompletionCallback();
				}; //callback

				AnimationSerializer.ReadFramesAtFrameRange(InMinFrameId, InMaxFrameId, OnReadComplete);
			});
			return true;
		}
		else
		{
			AnimationSerializer.Close();
		}
	}

	return false;
}
#undef LOCTEXT_NAMESPACE // "MovieSceneAnimationTrackRecorder"
