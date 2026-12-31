// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "Misc/Guid.h"
#include "USDAnimOptions.h"

class ULevelSequence;
class UWorld;
struct FUSDAnimFile;

namespace UE::SequencerAnimUSD
{
	struct FImportRequest
	{
		/** Used to spawn a transient player when no Sequencer is open on the sequence; null uses the editor world. */
		UWorld* World = nullptr;
		ULevelSequence* Sequence = nullptr;

		/** The candidates of the Selected target: any binding of each character. */
		TArray<FGuid> TargetBindings;

		/** Bindings chosen for file characters by index, which pairing leaves alone; an invalid binding leaves the character out. */
		TMap<int32, FGuid> CharacterTargets;

		FUSDAnimImportOptions Options;

		/** Fills the match report without changing the sequence. */
		bool bPreviewOnly = false;
	};

	/** What character pairing compares, for a file character or a candidate binding. */
	struct FPairingIdentity
	{
		FGuid BindingGuid;
		FString ActorLabel;
		FString BindingName;

		/** What pairing by contents compares. */
		FString ActorClassPath;
		TArray<FString> SkeletalMeshPaths;
		TArray<FString> SkeletonPaths;
		TArray<FString> RigAssets;
		TArray<FGuid> RigVariantGuids;
	};

	struct FPairing
	{
		/** Index of the paired candidate, or INDEX_NONE. */
		int32 CandidateIndex = INDEX_NONE;

		/** The rule that paired the character, or why it wasn't paired. */
		FString MatchedBy;
	};

	/**
	 * Pairs each file character with at most one candidate, each candidate used once. Rules, in order: binding GUID and actor
	 * label, actor label, binding name, binding GUID alone. With bPairRemaining, the characters left over are then paired by
	 * contents: Control Rig asset or variant, skeletal mesh, skeleton, actor class; and a single character and a single
	 * candidate left over are paired too. Candidates that tie within a rule are reported in OutWarnings and left to the later rules.
	 */
	TArray<FPairing> PairCharacters(const TArray<FPairingIdentity>& Characters, const TArray<FPairingIdentity>& Candidates, bool bPairRemaining, TArray<FString>& OutWarnings);

	/** Reads a SequencerAnimUSD file and imports it into the request's sequence, in one undoable transaction. */
	FUSDAnimResult ImportFromFile(const FImportRequest& Request, const FString& FilePath);

	/** Imports a file that was already read. */
	FUSDAnimResult ImportFile(const FImportRequest& Request, const FUSDAnimFile& File);

	/** Imports a file that was already read from FilePath; the read's warnings and notes go first in the result's messages. */
	FUSDAnimResult ImportFile(const FImportRequest& Request, const FUSDAnimFile& File, const FString& FilePath, const FUSDAnimMessages& ReadMessages);
}
