// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimEvaluator.h"

#include "ConstraintsManager.h"
#include "Editor.h"
#include "Channels/MovieSceneTimeWarpChannel.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "Evaluation/MovieSceneSequenceHierarchy.h"
#include "Evaluation/MovieScenePlayback.h"
#include "ILevelSequenceEditorToolkit.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "LevelSequenceActor.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "LevelSequencePlayer.h"
#include "MovieScene.h"
#include "MovieSceneCommonHelpers.h"
#include "MovieSceneSequencePlaybackSettings.h"
#include "MovieSceneToolHelpers.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Transform/AnimationEvaluation.h"

namespace UE::SequencerAnimUSD
{
	namespace EvaluatorPrivate
	{
		TSharedPtr<ISequencer> GetSequencerEditing(ULevelSequence* EditedAsset)
		{
			if (!GEditor || !EditedAsset)
			{
				return nullptr;
			}
			IAssetEditorInstance* AssetEditor = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(EditedAsset, false);
			ILevelSequenceEditorToolkit* LevelSequenceEditor = static_cast<ILevelSequenceEditorToolkit*>(AssetEditor);
			return LevelSequenceEditor ? LevelSequenceEditor->GetSequencer() : nullptr;
		}
	}

	TSharedPtr<ISequencer> FSequenceEvaluator::FindSequencerFor(const ULevelSequence* InSequence)
	{
		for (ULevelSequence* Candidate : { const_cast<ULevelSequence*>(InSequence), ULevelSequenceEditorBlueprintLibrary::GetCurrentLevelSequence() })
		{
			TSharedPtr<ISequencer> CandidateSequencer = EvaluatorPrivate::GetSequencerEditing(Candidate);
			if (CandidateSequencer.IsValid() && CandidateSequencer->GetFocusedMovieSceneSequence() == InSequence)
			{
				return CandidateSequencer;
			}
		}
		return nullptr;
	}

	FSequenceEvaluator::FSequenceEvaluator(UWorld* InWorld, ULevelSequence* InSequence)
		: WeakWorld(InWorld)
		, WeakSequence(InSequence)
	{
		if (!InSequence || !InSequence->GetMovieScene())
		{
			return;
		}

		Sequencer = FindSequencerFor(InSequence);
		if (Sequencer.IsValid())
		{
			Player = Sequencer.Get();
			TemplateID = Sequencer->GetFocusedTemplateID();
			RootToLocalTransform = Sequencer->GetFocusedMovieSceneSequenceTransformUnwarped();
			SpawnableRestoreState = MakeUnique<FAllSpawnableRestoreState>(Player->GetSharedPlaybackState().ToSharedPtr());
			return;
		}

		UWorld* World = InWorld ? InWorld : (GEditor ? GEditor->GetEditorWorldContext().World() : nullptr);
		if (!World)
		{
			return;
		}
		WeakWorld = World;

		ALevelSequenceActor* PlayerActor = nullptr;
		FMovieSceneSequencePlaybackSettings Settings;
		// Lets RestoreState() put back what the evaluations animated in the level
		Settings.FinishCompletionStateOverride = EMovieSceneCompletionModeOverride::ForceRestoreState;
		ULevelSequencePlayer* LevelPlayer = ULevelSequencePlayer::CreateLevelSequencePlayer(World, InSequence, Settings, PlayerActor);
		if (!LevelPlayer)
		{
			return;
		}
		WeakLevelPlayer = LevelPlayer;
		WeakPlayerActor = PlayerActor;
		Player = LevelPlayer;
		// Captures pre-animated state, as Play() does for ForceRestoreState
		Player->GetEvaluationTemplate().EnableGlobalPreAnimatedStateCapture();
		SpawnableRestoreState = MakeUnique<FAllSpawnableRestoreState>(Player->GetSharedPlaybackState().ToSharedPtr(), InSequence->GetMovieScene());

		// Evaluates once at the playback start so spawnables exist, silently so no events or repeaters fire
		EvaluateAtTick(FFrameTime(InSequence->GetMovieScene()->GetPlaybackRange().GetLowerBoundValue()));
	}

	FSequenceEvaluator::~FSequenceEvaluator()
	{
		SpawnableRestoreState.Reset();

		if (ULevelSequencePlayer* LevelPlayer = WeakLevelPlayer.Get())
		{
			// The player never plays, and Stop() restores only a playing or paused player, so the level is put back explicitly. After the
			// spawnable restore above has ended its transaction, so nothing the restore changes is undone with it
			LevelPlayer->RestoreState();
			LevelPlayer->Stop();
		}
		if (ALevelSequenceActor* PlayerActor = WeakPlayerActor.Get())
		{
			if (UWorld* World = PlayerActor->GetWorld())
			{
				World->DestroyActor(PlayerActor);
			}
		}
		if (Sequencer.IsValid())
		{
			Sequencer->ForceEvaluate();
		}
	}

	UWorld* FSequenceEvaluator::GetWorld() const
	{
		if (Sequencer.IsValid())
		{
			if (UObject* Context = Sequencer->GetPlaybackContext())
			{
				return Context->GetWorld();
			}
		}
		return WeakWorld.Get();
	}

	TArray<UObject*> FSequenceEvaluator::FindBoundObjects(const FGuid& BindingGuid) const
	{
		TArray<UObject*> Objects;
		if (!Player)
		{
			return Objects;
		}
		for (const TWeakObjectPtr<>& WeakObject : Player->FindBoundObjects(BindingGuid, TemplateID))
		{
			if (UObject* Object = WeakObject.Get())
			{
				Objects.Add(Object);
			}
		}
		return Objects;
	}

	bool FSequenceEvaluator::IsBoundToSpawnable(const FGuid& BindingGuid) const
	{
		ULevelSequence* Sequence = WeakSequence.Get();
		return Player && Sequence && MovieSceneHelpers::IsBoundToAnySpawnable(Sequence, BindingGuid, Player->GetSharedPlaybackState());
	}

	void FSequenceEvaluator::EvaluateAtTick(FFrameTime LocalTime) const
	{
		const ULevelSequence* Sequence = WeakSequence.Get();
		if (!Player || !Sequence)
		{
			return;
		}

		// Root times are in the root sequence's ticks, which a focused subsequence's can differ from
		const FFrameRate RootTickResolution = Sequencer.IsValid() ? Sequencer->GetRootTickResolution() : Sequence->GetMovieScene()->GetTickResolution();
		FFrameTime GlobalTime = RootToLocalTransform.Inverse().TryTransformTime(LocalTime).Get(LocalTime);
		// A Play Rate root warp is applied to the evaluated time, as Sequencer playback does; a Time root warp is applied by the template
		const FMovieSceneSequenceTransform PlaybackWarp = GetGlobalPlaybackWarpTransform();
		if (!PlaybackWarp.IsIdentity())
		{
			GlobalTime = PlaybackWarp.TransformTime(GlobalTime);
		}
		const FMovieSceneContext Context = FMovieSceneContext(FMovieSceneEvaluationRange(GlobalTime, RootTickResolution), Player->GetPlaybackStatus()).SetHasJumped(true).SetIsSilent(true);
		Player->GetEvaluationTemplate().EvaluateSynchronousBlocking(Context);

		if (UWorld* World = GetWorld())
		{
			const UE::Anim::FEvaluationForCachingScope CachingScope(GetFrameDeltaTime());
			FConstraintsManagerController::Get(World).EvaluateAllConstraints();
		}
	}

	void FSequenceEvaluator::SetFrameStep(int32 InFrameStep)
	{
		FrameStep = FMath::Max(1, InFrameStep);
	}

	float FSequenceEvaluator::GetFrameDeltaTime() const
	{
		const ULevelSequence* Sequence = WeakSequence.Get();
		const double DisplayRate = Sequence ? Sequence->GetMovieScene()->GetDisplayRate().AsDecimal() : 30.0;
		return static_cast<float>(FrameStep) * (DisplayRate > 0.0 ? static_cast<float>(1.0 / DisplayRate) : 1.f / 30.f);
	}

	FMovieSceneSequenceTransform FSequenceEvaluator::GetGlobalPlaybackWarpTransform() const
	{
		if (Sequencer.IsValid())
		{
			return Sequencer->GetGlobalPlaybackWarpTransform();
		}
		if (Player)
		{
			const FMovieSceneSequenceHierarchy* Hierarchy = Player->GetEvaluationTemplate().GetHierarchy();
			if (Hierarchy && Hierarchy->GetRootTransform().FindFirstWarpDomain() == UE::MovieScene::ETimeWarpChannelDomain::PlayRate)
			{
				return Hierarchy->GetRootTransform();
			}
		}
		return FMovieSceneSequenceTransform();
	}
}
