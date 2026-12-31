// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Filters/CurveEditorSmartReduceFilter.h"
#include "Misc/FrameNumber.h"
#include "MovieSceneBindingProxy.h"
#include "UObject/NameTypes.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"
#include "USDAnimTypes.h"

#include "USDAnimOptions.generated.h"

/** Which bindings an import may put the file's characters on. */
UENUM(BlueprintType)
enum class EUSDAnimImportTarget : uint8
{
	/** The bindings selected in Sequencer, or the ones passed to the library. A component binding stands for its character. */
	Selected,
	/** Every binding of the target sequence. */
	Match
};

/** Where an import puts the start of the file's export range. */
UENUM(BlueprintType)
enum class EUSDAnimImportTime : uint8
{
	/** The Sequencer playhead; the specified frame when no Sequencer is open on the sequence. */
	CurrentFrame,
	SpecifiedFrame,
	/** The start of Sequencer's selection range; the specified frame without one. With Fit, the range's last frame is the fit end. */
	SelectionRange
};

/** What an import does to the keys of existing sections it writes into. */
UENUM(BlueprintType)
enum class EUSDAnimImportMerge : uint8
{
	/** Moves the target's keys at or after the import frame later by the imported length. */
	Insert,
	/** Writes the file's channels over the imported range and moves nothing; at a weight other than 1 it blends them with the target's. */
	Replace,
	/** Adds the file's change from its first imported frame to the target's channels over the imported range, times MergeWeight, and moves nothing. */
	Additive
};

UENUM(BlueprintType)
enum class EUSDAnimGlobalTimeWarpImport : uint8
{
	Ignore,
	/** Replace the sequence's time warp track with the file's time warp. */
	Replace
};

/** How keys made from baked samples are reduced, as in Load Animation. */
UENUM(BlueprintType)
enum class EUSDAnimBakedKeyReduction : uint8
{
	/** One key per baked sample. */
	None,
	/** Key every sample, then smart reduce the imported keys. */
	SmartReduce,
	/** Key a sample every BakeInterval display frames, plus the last one. */
	Bake
};

UENUM(BlueprintType)
enum class EUSDAnimMatchStatus : uint8
{
	Matched,
	/** A control found through ControlNameMap. */
	Mapped,
	/** A control found through the rig's renamed controls. */
	Renamed,
	WillCreate,
	Missing,
	/** A control whose type differs from the file's; the channels with the same names import. */
	TypeMismatch,
	Skipped,
	/** Keyed from the file's baked data. */
	UsesBaked
};

/** Options for exporting Level Sequence animation to a SequencerAnimUSD file. */
USTRUCT(BlueprintType)
struct FUSDAnimExportOptions
{
	GENERATED_BODY()

	/**
	 * Bake every control of each Control Rig track: transform controls as world transforms, the others as values. Controls
	 * with a rotation order, a space channel or a constraint are baked either way, since import may need them.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export")
	bool bBakeControls = true;

	/** Bake the skeleton of each skeletal mesh with its joint and morph target animation. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export")
	bool bExportSkeleton = true;

	/** Bake every curve the skeletal meshes evaluate. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export")
	bool bExportCurves = true;

	/** Bake the character and component transforms. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export")
	bool bExportTransforms = true;

	/** Write the anim layers. When off, every section is still written with its row, blend type, row name and flags. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export")
	bool bExportAnimLayers = true;

	/** Write the section and global time warps. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export")
	bool bExportTimeWarps = true;

	/** Bake every Nth display frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export", meta = (ClampMin = "1", UIMin = "1"))
	int32 BakeFrameStep = 1;

	/** When false, the playback range is baked. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export")
	bool bUseCustomFrameRange = false;

	/** Display frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export", meta = (EditCondition = "bUseCustomFrameRange"))
	FFrameNumber StartFrame;

	/** Display frame, inclusive. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Export", meta = (EditCondition = "bUseCustomFrameRange"))
	FFrameNumber EndFrame;
};

/** Options for importing a SequencerAnimUSD file into a Level Sequence. */
USTRUCT(BlueprintType)
struct FUSDAnimImportOptions
{
	GENERATED_BODY()

	/** Which bindings the file's characters may go on. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	EUSDAnimImportTarget Target = EUSDAnimImportTarget::Selected;

	/** Where the start of the file's export range goes. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	EUSDAnimImportTime ImportTime = EUSDAnimImportTime::CurrentFrame;

	/** Display frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import", meta = (EditCondition = "ImportTime == EUSDAnimImportTime::SpecifiedFrame"))
	FFrameNumber SpecifiedFrame;

	/** Import only part of the file: its frames from SourceStartFrame to SourceEndFrame, clamped to its export range. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bUseSourceRange = false;

	/** File display frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import", meta = (EditCondition = "bUseSourceRange"))
	FFrameNumber SourceStartFrame;

	/** File display frame, inclusive. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import", meta = (EditCondition = "bUseSourceRange"))
	FFrameNumber SourceEndFrame;

	/** Scale the imported frames so their last one lands on FitEndFrame, or on the selection range's last frame with At Selection Range. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bFitToRange = false;

	/** Display frame, inclusive. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import", meta = (EditCondition = "bFitToRange && ImportTime != EUSDAnimImportTime::SelectionRange"))
	FFrameNumber FitEndFrame;

	/** What happens to the keys of existing sections the file's keys go into. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	EUSDAnimImportMerge Merge = EUSDAnimImportMerge::Insert;

	/** How much of the file goes into the range with Replace and Additive; 1 is all of it, and values outside 0 to 1 extrapolate. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import", meta = (UIMin = "0", UIMax = "1", EditCondition = "Merge != EUSDAnimImportMerge::Insert"))
	float MergeWeight = 1.0f;

	/**
	 * Import the base Transform section of each actor relative to the actor: every channel's keys move by the actor's value at the import frame
	 * minus the file's value at its export start, so the animation starts where the actor is. Keys under a constraint or attach section keep the
	 * file's values, as does every key of a channel that starts under one. Where a constraint or attach section of the actor's own still holds it
	 * at the import frame after the import, the actor's value is its offset from that parent. Off imports the file's values as they are.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bImportRelative = true;

	/** Import each Control Rig track that has this control relative to it: the rig's imported pose moves so the control starts where it is. None is off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	FName RelativeAnchor;

	/** The relative anchor is each target rig's last selected control, instead of RelativeAnchor. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bRelativeToSelectedControl = false;

	/** Create the Control Rig, Transform and Attach tracks, sections and component bindings that the file has and the target doesn't. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bCreateMissingData = true;

	/** Put the file's layered sections into anim layers, creating the layers they need; needs Sequencer open on the sequence. When off, sections go on their file rows. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bImportAnimLayers = true;

	/** Recreate space switches. When off, or when a space element isn't on the rig, the control is keyed from its baked data. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bCreateSpaces = true;

	/** Recreate constraints; needs Sequencer open on the sequence. When off, or when a parent isn't found, the child is keyed from its baked data. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bCreateConstraints = true;

	/**
	 * Give controls on the tracks the import creates the file's rotation orders. Controls on existing tracks keep theirs. When off, or on an
	 * existing track, controls whose orders differ are keyed from their baked data.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bApplyRotationOrders = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bImportAttachments = true;

	/** Import section time warps onto the sections the import creates. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bImportTimeWarps = true;

	/** What happens to the file's global time warp. Replace warps controls keyed from baked data twice: their samples already hold the file's warp. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	EUSDAnimGlobalTimeWarpImport GlobalTimeWarp = EUSDAnimGlobalTimeWarpImport::Ignore;

	/** Key every control from its baked data, even when its source channels could be imported. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bPreferBakedTransforms = false;

	/** How keys made from baked samples are reduced. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	EUSDAnimBakedKeyReduction BakedKeyReduction = EUSDAnimBakedKeyReduction::None;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import", meta = (EditCondition = "BakedKeyReduction == EUSDAnimBakedKeyReduction::SmartReduce"))
	FSmartReduceParams SmartReduce;

	/** Display frames between the keys of baked samples. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import", meta = (ClampMin = "1", UIMin = "1", EditCondition = "BakedKeyReduction == EUSDAnimBakedKeyReduction::Bake"))
	int32 BakeInterval = 1;

	/** Only import these controls. Empty imports every control. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	TArray<FName> ControlFilter;

	/** Only import the controls selected in the viewport, added to ControlFilter. A rig with none selected and an empty filter imports none of its controls. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	bool bOnlySelectedControls = false;

	/** File control name to target control name, for every Control Rig track. Not saved with the settings; the menu fills it from the session map. */
	UPROPERTY(Transient, BlueprintReadWrite, Category = "Import")
	TMap<FName, FName> ControlNameMap;
};

/** A binding chosen for a file character, used instead of the pairing rules. */
USTRUCT(BlueprintType)
struct FUSDAnimCharacterTarget
{
	GENERATED_BODY()

	/** Index in the file's characters, as in FUSDAnimCharacterMatch. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	int32 FileCharacterIndex = INDEX_NONE;

	/** Any binding of the character to import onto; an invalid binding leaves the character out. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Import")
	FMovieSceneBindingProxy Binding;
};

/** One line of an import preview or result. */
USTRUCT(BlueprintType)
struct FUSDAnimMatchEntry
{
	GENERATED_BODY()

	/** Nesting level for display: 0 anim layer or character, 1 component, 2 track, 3 section, 4 control, space, constraint or attach parent. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	int32 Depth = 0;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FString Label;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	EUSDAnimMatchStatus Status = EUSDAnimMatchStatus::Matched;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FString Detail;

	/** The file character a character entry stands for; INDEX_NONE for the other entries. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	int32 FileCharacterIndex = INDEX_NONE;
};

/** Where a file character went. */
USTRUCT(BlueprintType)
struct FUSDAnimCharacterMatch
{
	GENERATED_BODY()

	/** Index in the file's characters. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	int32 FileCharacterIndex = INDEX_NONE;

	/** The character's binding name in the file. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FString FileCharacterName;

	/** The target binding; invalid when the character wasn't paired. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FGuid TargetBinding;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FString TargetName;

	/** The rule that paired it, for example "actor label", or why it wasn't paired. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FString MatchedBy;

	/** The target was chosen for the character (FUSDAnimCharacterTarget, or the import dialog) instead of paired by the rules. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	bool bChosenTarget = false;
};

USTRUCT(BlueprintType)
struct FUSDAnimMatchResult
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	TArray<FUSDAnimCharacterMatch> Characters;

	/** Anim layers, then components, tracks, sections and controls with their status, in file order. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	TArray<FUSDAnimMatchEntry> Entries;
};

/** What an export or import did. */
USTRUCT(BlueprintType)
struct FUSDAnimResult
{
	GENERATED_BODY()

	/** Whether the operation succeeded; C++ only, since the script functions raise when it fails. */
	bool bSuccess = false;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FString FilePath;

	/** The file's header, with the names of its character prims. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FUSDAnimHeader Header;

	/** Source channels, including section weights, constraint and space channels and time warp curves. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	int32 NumChannels = 0;

	/** Export: controls baked. Import: controls and components keyed from baked data. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	int32 NumBakedControls = 0;

	/** Import and preview: where each character, component, track, section and control went. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FUSDAnimMatchResult Match;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "USD Anim")
	FUSDAnimMessages Messages;
};

/** The export menu's settings, which its dialog edits and saves between sessions. Pass Options to ExportAnimToUSD to export as the menu does. */
UCLASS(BlueprintType, config = EditorPerProjectUserSettings, MinimalAPI)
class USequencerAnimUSDExportSettings : public UObject
{
	GENERATED_BODY()

public:
	/** Puts the options back to their defaults. */
	void ResetToDefault()
	{
		Options = FUSDAnimExportOptions();
	}

	UPROPERTY(EditAnywhere, BlueprintReadWrite, config, Category = "Export", meta = (ShowOnlyInnerProperties))
	FUSDAnimExportOptions Options;

	/** The last export wrote text (.usda); its file type is listed first next time. */
	UPROPERTY(config)
	bool bLastExportWasText = true;
};

/** The import menu's settings, which its dialog edits and saves between sessions. Pass Options to ImportAnimFromUSD to import as the menu does. */
UCLASS(BlueprintType, config = EditorPerProjectUserSettings, MinimalAPI)
class USequencerAnimUSDImportSettings : public UObject
{
	GENERATED_BODY()

public:
	/** Puts the options back to their defaults. */
	void ResetToDefault()
	{
		Options = FUSDAnimImportOptions();
	}

	UPROPERTY(EditAnywhere, BlueprintReadWrite, config, Category = "Import", meta = (ShowOnlyInnerProperties))
	FUSDAnimImportOptions Options;
};

/**
 * The import menu's control name map for the editor session, its class default object; not saved. The import dialog edits it and loads
 * and saves it as a map file. Pass Entries as an import's Options.ControlNameMap to import as the menu does.
 */
UCLASS(Transient, BlueprintType, MinimalAPI)
class USequencerAnimUSDControlNameMap : public UObject
{
	GENERATED_BODY()

public:
	/** File control name to target control name. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Control Name Map")
	TMap<FName, FName> Entries;

	/** The map file it was last loaded from or saved to. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Control Name Map")
	FString SourceFile;
};
