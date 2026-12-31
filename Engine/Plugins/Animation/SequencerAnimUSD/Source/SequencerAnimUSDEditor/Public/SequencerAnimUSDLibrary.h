// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AsyncFunctionResult/AsyncFunctionResult.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "MovieSceneBindingProxy.h"
#include "ToolsetCore/ToolsetProvider.h"
#include "USDAnimOptions.h"

#include "SequencerAnimUSDLibrary.generated.h"

#define UE_API SEQUENCERANIMUSDEDITOR_API

class ULevelSequence;
class UWorld;

/** Async function result that completes with what an export or import did. */
UCLASS(BlueprintType, MinimalAPI)
class USequencerAnimUSDAsyncResult : public UAsyncFunctionResult
{
	GENERATED_BODY()

public:
	bool SetValue(const FUSDAnimResult& InValue)
	{
		return MaybeBroadcastSuccessfulCompletion(FUSDAnimResult(InValue), Value);
	}

	/** The header, counts, match report, warnings and notes. */
	UPROPERTY(BlueprintReadOnly, Category = "USD Anim")
	FUSDAnimResult Value;
};

/**
 * Exports and imports Level Sequence animation as SequencerAnimUSD files (OpenUSD). Every function raises a script error when it fails.
 * Script errors that engine library calls raise inside an export or import come back as warnings in its result.
 */
UCLASS(MinimalAPI)
class USequencerAnimUSDLibrary : public UBlueprintFunctionLibrary, public IToolsetProvider
{
	GENERATED_BODY()

public:
	//~ Begin IToolsetProvider
	/** Every tool reads or writes a file at a native path, which bypasses asset permissions, so a restricted provider gets none of them. */
	UE_API virtual bool IsToolsetHidden_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const override;
	//~ End IToolsetProvider

	/**
	 * Export the animation of the characters that own the bindings to a USD file: Control Rig, Transform and Attach tracks,
	 * plus baked transforms, skeletons, curves and controls that any USD tool can play. A character is an actor binding with
	 * its component bindings, so a component binding exports its whole character. The extension picks text (.usda) or
	 * binary (.usdc, .usd).
	 * @param World World to evaluate the sequence in when no Sequencer is open on it; null uses the editor world
	 * @param LevelSequence Sequence that owns the bindings
	 * @param Bindings Bindings whose characters are exported, in file order
	 * @param FilePath File to write
	 * @param Options What to bake, and over which frames
	 * @return The written header, counts, warnings and notes
	 */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Write"))
	static UE_API FUSDAnimResult ExportAnimToUSD(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& Bindings, const FString& FilePath, const FUSDAnimExportOptions& Options);

	/** ExportAnimToUSD after the next world tick; the result completes with what it returns, or fails with what it raises. */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Write"))
	static UE_API USequencerAnimUSDAsyncResult* ExportAnimToUSDAsync(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& Bindings, const FString& FilePath, const FUSDAnimExportOptions& Options);

	/**
	 * Import a SequencerAnimUSD file into a level sequence, in one undoable transaction. Each file character is paired with a
	 * target binding; its tracks, sections, controls, spaces, constraints, attachments and time warps are found or created,
	 * and its keys are inserted at the import frame, moving the target sections' later keys after them. Constraints, rotation
	 * orders and baked transform keys need the sequence open in Sequencer.
	 * @param World World to evaluate the sequence in when no Sequencer is open on it; null uses the editor world
	 * @param LevelSequence Sequence to import into
	 * @param TargetBindings Bindings to import onto when Options.Target is Selected; a component binding stands for its character
	 * @param CharacterTargets Bindings chosen for file characters, used instead of the pairing rules; empty pairs every character by the rules
	 * @param FilePath File to read
	 * @param Options How characters are paired, where the keys go and what may be created
	 * @return The pairing and match report, counts, warnings and notes
	 */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Write"))
	static UE_API FUSDAnimResult ImportAnimFromUSD(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& TargetBindings,
		const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FString& FilePath, const FUSDAnimImportOptions& Options);

	/** ImportAnimFromUSD after the next world tick; the result completes with what it returns, or fails with what it raises. */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Write"))
	static UE_API USequencerAnimUSDAsyncResult* ImportAnimFromUSDAsync(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& TargetBindings,
		const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FString& FilePath, const FUSDAnimImportOptions& Options);

	/**
	 * Report what importing a SequencerAnimUSD file would do, without changing the sequence: the character pairing, then each
	 * component, track, section and control with its status.
	 * @param World World to evaluate the sequence in when no Sequencer is open on it; null uses the editor world
	 * @param LevelSequence Sequence the import would go into
	 * @param TargetBindings Bindings to import onto when Options.Target is Selected
	 * @param CharacterTargets Bindings chosen for file characters, used instead of the pairing rules; empty pairs every character by the rules
	 * @param FilePath File to read
	 * @param Options The import options to preview
	 * @return The match report, warnings and notes
	 */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Read"))
	static UE_API FUSDAnimResult PreviewUSDAnimImport(UWorld* World, ULevelSequence* LevelSequence, const TArray<FMovieSceneBindingProxy>& TargetBindings,
		const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FString& FilePath, const FUSDAnimImportOptions& Options);

	/**
	 * Read the header of a SequencerAnimUSD file without loading its prims.
	 * @param FilePath File to read
	 * @return The file's header
	 */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Read"))
	static UE_API FUSDAnimHeader ReadUSDAnimHeader(const FString& FilePath);

	/**
	 * Check a SequencerAnimUSD file against the format. Errors are problems that would make an import wrong, and an import refuses
	 * the file; warnings are data that an import ignores or reads with a fallback. Raises only when the file can't be opened.
	 * @param FilePath File to check
	 * @return The file's errors and warnings; none for a valid file
	 */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Read"))
	static UE_API FUSDAnimMessages ValidateUSDAnimFile(const FString& FilePath);

	/**
	 * Read a control name map file: JSON whose "map" object maps file control names to target control names. Pass the map as an
	 * import's Options.ControlNameMap. Entries without a control name are skipped with a warning.
	 * @param FilePath File to read
	 * @return File control name to target control name
	 */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Read"))
	static UE_API TMap<FName, FName> LoadUSDAnimControlNameMap(const FString& FilePath);

	/**
	 * Write a control name map file, with its entries sorted by file control name.
	 * @param FilePath File to write (.json)
	 * @param Map File control name to target control name
	 */
	UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Write"))
	static UE_API void SaveUSDAnimControlNameMap(const FString& FilePath, const TMap<FName, FName>& Map);
};

#undef UE_API
