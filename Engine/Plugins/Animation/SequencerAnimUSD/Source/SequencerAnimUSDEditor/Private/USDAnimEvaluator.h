// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Evaluation/MovieSceneSequenceTransform.h"
#include "Misc/FrameTime.h"
#include "Misc/Guid.h"
#include "MovieSceneSequenceID.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "UObject/WeakObjectPtr.h"

class ALevelSequenceActor;
class IMovieScenePlayer;
class ISequencer;
class ULevelSequence;
class ULevelSequencePlayer;
class UWorld;
struct FAllSpawnableRestoreState;

namespace UE::SequencerAnimUSD
{
	/**
	 * Evaluates a level sequence at any time without broadcasting time changes. Uses the open Sequencer when it is focused
	 * on the sequence, otherwise a transient player. Restores spawnables and Sequencer's state on destruction.
	 */
	class FSequenceEvaluator
	{
	public:
		FSequenceEvaluator(UWorld* InWorld, ULevelSequence* InSequence);
		~FSequenceEvaluator();

		FSequenceEvaluator(const FSequenceEvaluator&) = delete;
		FSequenceEvaluator& operator=(const FSequenceEvaluator&) = delete;

		bool IsValid() const
		{
			return Player != nullptr;
		}

		/** The open Sequencer focused on this sequence, if any. */
		TSharedPtr<ISequencer> GetSequencer() const
		{
			return Sequencer;
		}

		UWorld* GetWorld() const;

		TArray<UObject*> FindBoundObjects(const FGuid& BindingGuid) const;

		/** True for legacy spawnables and for bindings whose custom binding spawns its object. */
		bool IsBoundToSpawnable(const FGuid& BindingGuid) const;

		/** Evaluates the sequence and all constraints at a time local to the sequence, in ticks. */
		void EvaluateAtTick(FFrameTime LocalTime) const;

		/** The display frames between two evaluations, which scales GetFrameDeltaTime. Defaults to 1. */
		void SetFrameStep(int32 InFrameStep);

		/** The display frames between two evaluations in seconds, used as the animation delta time while evaluating rigs. */
		float GetFrameDeltaTime() const;

		/** Finds the Sequencer editing InSequence as its focused sequence. */
		static TSharedPtr<ISequencer> FindSequencerFor(const ULevelSequence* InSequence);

	private:
		/** The root Play Rate warp Sequencer applies to playback times, identity without one */
		FMovieSceneSequenceTransform GetGlobalPlaybackWarpTransform() const;

		TWeakObjectPtr<UWorld> WeakWorld;
		TWeakObjectPtr<ULevelSequence> WeakSequence;
		TSharedPtr<ISequencer> Sequencer;
		IMovieScenePlayer* Player = nullptr;
		TWeakObjectPtr<ULevelSequencePlayer> WeakLevelPlayer;
		TWeakObjectPtr<ALevelSequenceActor> WeakPlayerActor;
		FMovieSceneSequenceID TemplateID = MovieSceneSequenceID::Root;
		FMovieSceneSequenceTransform RootToLocalTransform;
		int32 FrameStep = 1;
		TUniquePtr<FAllSpawnableRestoreState> SpawnableRestoreState;
	};
}
