// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Misc/Guid.h"
#include "USDAnimOptions.h"

class ULevelSequence;
class UMovieScene;
class UWorld;

namespace UE::SequencerAnimUSD
{
	struct FExportRequest
	{
		/** Used to spawn a transient player when no Sequencer is open on the sequence; null uses the editor world. */
		UWorld* World = nullptr;
		ULevelSequence* Sequence = nullptr;

		/** Any binding of each character to export: its actor binding or one of its component bindings. */
		TArray<FGuid> Bindings;

		FUSDAnimExportOptions Options;
	};

	/** Walks possessable parents up to the actor binding, possessable or spawnable, that owns the character. */
	FGuid FindCharacterRootBinding(UMovieScene& MovieScene, const FGuid& BindingGuid);

	/** The character's root binding followed by the component bindings parented to it. */
	TArray<FGuid> GetCharacterBindings(UMovieScene& MovieScene, const FGuid& RootBinding);

	/** True when the character that owns the binding has Control Rig, Transform or Attach tracks. */
	bool HasExportableTracks(UMovieScene& MovieScene, const FGuid& BindingGuid);

	/**
	 * Gathers the characters of the request's bindings, bakes them all in one sequence evaluation per frame and writes the
	 * file; the extension picks text (.usda) or binary (.usdc, .usd).
	 */
	FUSDAnimResult ExportToFile(const FExportRequest& Request, const FString& FilePath);

	/** Logs a result's messages to LogSequencerAnimUSD; its errors only with bLogErrors. */
	void LogResult(const TCHAR* Operation, const FUSDAnimResult& Result, bool bLogErrors = true);
}
