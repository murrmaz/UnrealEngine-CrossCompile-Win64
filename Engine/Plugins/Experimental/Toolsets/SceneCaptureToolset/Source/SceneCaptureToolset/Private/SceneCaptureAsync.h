// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/Async.h"
#include "Async/Future.h"
#include "Engine/World.h"
#include "IImageWrapperModule.h"
#include "ImageUtils.h"
#include "Modules/ModuleManager.h"
#include "SceneCaptureToolset.h"
#include "Tasks/Task.h"
#include "Templates/ValueOrError.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

namespace UE::SceneCaptureToolset
{
	using FCaptureOrError = TValueOrError<FSceneCaptureResult, FString>;

	/**
	 * Takes the world out of Metadata, so the closure that crosses to a worker holds no UObject pointer.
	 * The game thread puts it back, if the world is still alive, when it completes the result.
	 */
	inline TWeakObjectPtr<UWorld> TakeWorld(FSceneCaptureMetadata& Metadata)
	{
		const TWeakObjectPtr<UWorld> World = Metadata.World.World;
		Metadata.World.World = nullptr;
		return World;
	}

	/**
	 * Completes AsyncResult from the image Read yields: Finish runs on a worker, and what it returns completes the result on the game thread,
	 * where KeepAlive is released too and World is restored to the result's metadata.
	 */
	inline void CompleteWhenRead(
		UToolCallAsyncResultSceneCapture* AsyncResult,
		TWeakObjectPtr<UWorld> World,
		TFuture<FImageUtils::FReadbackResult>&& Read,
		TSharedPtr<void, ESPMode::ThreadSafe>&& KeepAlive,
		TUniqueFunction<FCaptureOrError(FImageUtils::FReadbackResult&&)>&& Finish)
	{
		// Loaded here: the worker must not be the first to load it.
		FModuleManager::LoadModuleChecked<IImageWrapperModule>("ImageWrapper");

		// Read may be fulfilled on the rendering thread, so the work goes to a task.
		Read.Next([Holder = TStrongObjectPtr<UToolCallAsyncResultSceneCapture>(AsyncResult), World, KeepAlive = MoveTemp(KeepAlive), Finish = MoveTemp(Finish)]
			(FImageUtils::FReadbackResult&& Image) mutable
		{
			UE::Tasks::Launch(UE_SOURCE_LOCATION,
				[Holder = MoveTemp(Holder), World, KeepAlive = MoveTemp(KeepAlive), Finish = MoveTemp(Finish), Image = MoveTemp(Image)]() mutable
			{
				FCaptureOrError Outcome = Finish(MoveTemp(Image));
				AsyncTask(ENamedThreads::GameThread, [Holder = MoveTemp(Holder), World, KeepAlive = MoveTemp(KeepAlive), Outcome = MoveTemp(Outcome)]() mutable
				{
					if (Outcome.HasValue())
					{
						FSceneCaptureResult& Value = Outcome.GetValue();
						Value.Metadata.World.World = World.Get();
						Holder->SetValue(MoveTemp(Value));
					}
					else
					{
						Holder->SetError(Outcome.GetError());
					}
				});
			}, UE::Tasks::ETaskPriority::BackgroundNormal);
		});
	}
}
