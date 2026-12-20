// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Delegates/Delegate.h"
#include "Misc/FrameNumber.h"
#include "Misc/Guid.h"
#include "UObject/Object.h"
#include "SequencerGhostOptions.generated.h"

/** Which times get ghosts: a frame step, key times, Sequencer marks or a list of frames. */
UENUM(BlueprintType)
enum class EGhostTiming : uint8
{
	/** Every N frames, set by CustomFrameStep. */
	FrameStep = 0,

	/** Frames where the ghosted controls have keys. */
	OnKeys = 1,

	/** Frames with Sequencer marks. */
	OnMarks = 2,

	/** The frames in CustomFrames, wherever the current time is. */
	CustomFrames = 3
};

/** How ghost fill colors are chosen. */
UENUM(BlueprintType)
enum class EGhostColorMode : uint8
{
	/** Pre/Post colors (or the original materials' color) from the ghost render settings. */
	Default = 0,

	/** Time Posing Center color in the full-weight band, blending from the timeline background to the Falloff color by weight in the falloff. */
	TimePosing = 1
};

/** Ghost settings: every field of the Ghosts menu except Auto Enable Custom Stencil. All are saved to the editor preferences. */
USTRUCT(BlueprintType)
struct FSequencerGhostSettings
{
	GENERATED_BODY()

	/** Show ghosts for the selected actors and controls, not only the pinned ones. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	bool bShowGhostsOnSelection = false;

	/** Let control ghosts be selected and moved to key the control at the ghost frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	bool bAllowGhostPosing = true;

	/** Which frames get ghosts: a frame step, the keys of the ghosted controls, Sequencer marks, or CustomFrames. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	EGhostTiming GhostTiming = EGhostTiming::FrameStep;

	/** The frame step when GhostTiming is FrameStep; 1 or more. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	int32 CustomFrameStep = 1;

	/** Frames before the current time that get ghosts; 0 or more. Used only when GhostTiming is FrameStep. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	int32 FramesBefore = 5;

	/** Frames after the current time that get ghosts; 0 or more. Used only when GhostTiming is FrameStep. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	int32 FramesAfter = 5;

	/** The frames that get ghosts when GhostTiming is CustomFrames, in display rate frames of the focused sequence. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	TArray<int32> CustomFrames;

	/**
	 * The most ghost frames drawn in total; 1 or more. Custom frames are drawn first, then marks, keys and frame steps, nearest the
	 * current time first. Ghosts pinned with kept settings use the current value, not the one they were pinned with.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	int32 MaxNumGhosts = 30;

	/** How ghosts are colored. TimePosing draws only the ghosts inside the Time Posing window, and uses the Pre/Post colors while Time Posing is off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	EGhostColorMode ColorMode = EGhostColorMode::Default;

	/** Draw the ghost fill. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	bool bShowGhostedObject = true;

	/** Draw ghosts with the object's own materials instead of the flat fill. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	bool bUseOriginalMaterials = false;

	/** Draw an outline around each ghost. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	bool bShowOutline = true;

	/** Outline thickness in screen pixels; 0 or more. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	double OutlineWidth = 2.0;

	/** Color of ghosts before the current time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	FLinearColor PreColor = FLinearColor(0.1f, 0.8f, 0.2f);

	/** Color of ghosts after the current time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	FLinearColor PostColor = FLinearColor(0.9f, 0.1f, 0.1f);

	/** Outline opacity of the ghost nearest the current time; 0 to 1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	double StartingOpacity = 1.0;

	/** Outline opacity of the ghost farthest from the current time; 0 to 1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	double EndOpacity = 0.25;

	/** Opacity of the flat fill as a fraction of the ghost's outline opacity; 0 to 1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	double FillOpacity = 0.15;

	/** Move each ghost sideways on screen in the active level viewport: left before the current time and right after it, one more step per ghost. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	bool bScreenSpaceExpand = false;

	/** Screen pixels between one ghost and the next when bScreenSpaceExpand is set; 0 or more. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Ghosts")
	int32 ScreenSpaceExpandPixels = 10;

	/** The frame step of the FrameStep timing. */
	SEQUENCERANIMTOOLS_API int32 GetEffectiveFrameStep() const;

	/** True when neither the ghosted object nor its outline would draw. */
	bool IsDrawingDisabled() const { return !bShowGhostedObject && !bShowOutline; }
};

/** A skeletal mesh ghost pose: local-space bone transforms, one per bone of the mesh's reference skeleton, and the component's world transform. */
struct FSequencerGhostPose
{
	TSharedPtr<const TArray<FTransform>> BoneSpaceTransforms;
	FTransform ComponentTransform = FTransform::Identity;
};

/** The poses a pinned skeletal mesh ghost keeps, by frame in the focused sequence's tick resolution. Its ghosts draw at these frames only. */
struct FSequencerGhostPoses
{
	TMap<FFrameNumber, FSequencerGhostPose> Poses;
};

/**
 * Options for the Toggle Ghosts feature: which frames around the current frame get ghosts and
 * which items are pinned. Render look (colors, opacity, outline) lives in
 * UAnimationGhostingSettings in the AnimationGhosting plugin.
 */
UCLASS(config = EditorPerProjectUserSettings)
class SEQUENCERANIMTOOLS_API USequencerGhostToolOptions : public UObject
{
	GENERATED_BODY()

public:
	/** Whether or not to show ghosts */
	UPROPERTY(EditAnywhere, Category = Ghosts)
	bool bShowGhosts = false;

	/** The number of display frames before the current frame to draw ghosts for */
	UPROPERTY(EditAnywhere, Config, Category = GhostMode, Meta = (ClampMin = "0"))
	int32 GhostFramesBefore = 5;

	/** The number of display frames after the current frame to draw ghosts for */
	UPROPERTY(EditAnywhere, Config, Category = GhostMode, Meta = (ClampMin = "0"))
	int32 GhostFramesAfter = 5;

	/** The most ghost frames drawn in total: custom frames first, then marks, keys and frame steps, nearest the current frame first */
	UPROPERTY(EditAnywhere, Config, Category = GhostMode, Meta = (ClampMin = "1"))
	int32 MaxNumGhosts = 30;

	/** The frame step within the before/after range */
	UPROPERTY(EditAnywhere, Config, Category = GhostMode, Meta = (ClampMin = "1", EditCondition = "GhostTiming == EGhostTiming::FrameStep"))
	int32 CustomFrameStep = 1;

	/** Which times get ghosts; only the frame step stays within the before/after range */
	UPROPERTY(EditAnywhere, Config, Category = GhostMode)
	EGhostTiming GhostTiming = EGhostTiming::FrameStep;

	/** The display rate frames that get ghosts when GhostTiming is set to Custom Frames */
	UPROPERTY(EditAnywhere, Config, Category = GhostMode)
	TArray<int32> CustomFrames;

	/** How ghost fill colors are chosen; Time Posing draws only the ghosts inside its window, and falls back to Default while it is off */
	UPROPERTY(EditAnywhere, Config, Category = GhostMode)
	EGhostColorMode ColorMode = EGhostColorMode::Default;

	/** Show ghosts on selected sequencer items in addition to pinned ones */
	UPROPERTY(EditAnywhere, Config, Category = AdvancedDisplay)
	bool bShowGhostsOnSelection = false;

	/** Let control ghosts be selected and moved to key the control at the ghost frame */
	UPROPERTY(EditAnywhere, Config, Category = GhostMode)
	bool bAllowGhostPosing = true;

	/** Move each ghost sideways on screen in the active level viewport: left before the current frame and right after it, one more step per ghost */
	UPROPERTY(EditAnywhere, Config, Category = AdvancedDisplay)
	bool bScreenSpaceExpand = false;

	/** Screen pixels between one ghost and the next when ghosts are moved sideways on screen */
	UPROPERTY(EditAnywhere, Config, Category = AdvancedDisplay, Meta = (ClampMin = "0"))
	int32 ScreenSpaceExpandPixels = 10;

	int32 GetEffectiveFrameStep() const;

	/** The current ghost settings: the fields of this object and the ghost render settings. */
	static FSequencerGhostSettings GetCurrentSettings();

	/** Sets the fields of this object and the ghost render settings, notifying for each changed field and saving both. */
	static void ApplySettings(const FSequencerGhostSettings& InSettings);

	/** Applies the default settings. Pins, ghost visibility and Auto Enable Custom Stencil are kept. */
	static void ResetSettingsToDefaults();

	/** Sets the frames of the Custom Frames timing, sorted and without duplicates. */
	void SetCustomFrames(TConstArrayView<int32> InFrames);
	void AddCustomFrame(int32 InFrame);
	void RemoveCustomFrame(int32 InFrame);
	void ClearCustomFrames();

	/** Sets which times get ghosts. */
	void SetGhostTiming(EGhostTiming InTiming);

	virtual void PostEditChangeProperty(struct FPropertyChangedEvent& PropertyChangedEvent) override
	{
		const FName PropertyName = (PropertyChangedEvent.Property != nullptr) ? PropertyChangedEvent.Property->GetFName() : NAME_None;
		OnGhostPropertyChanged.Broadcast(PropertyName);
		// An interactive change (e.g. a slider being dragged) is not saved.
		if (PropertyChangedEvent.ChangeType != EPropertyChangeType::Interactive)
		{
			SaveConfig();
		}
	}

	DECLARE_MULTICAST_DELEGATE_OneParam(FOnGhostPropertyChanged, FName);
	FOnGhostPropertyChanged OnGhostPropertyChanged;

	static USequencerGhostToolOptions* GetGhostOptions() { return GetMutableDefault<USequencerGhostToolOptions>(); }

	/**
	 * Pinned ghost items. Like the motion trail pin list, the options object stores only display
	 * name + guid; the per-sequencer trackers own the guid -> (control rig + control | component)
	 * resolution and react to the pin delegates below.
	 */
	struct FPinnedGhost
	{
		FText Name;
		FGuid GhostGuid;

		/** Set when the pin keeps the settings it was pinned with instead of following the current ones. */
		TSharedPtr<const FSequencerGhostSettings> KeptSettings;

		/** Set when the pin draws kept poses instead of evaluating the sequence; only skeletal mesh pins that keep settings. */
		TSharedPtr<const FSequencerGhostPoses> KeptPoses;

		bool operator==(const FGuid& InId) const { return GhostGuid == InId; }
	};

	int32 GetNumPinned() const;
	FPinnedGhost* GetPinnedGhost(int32 Index);
	int32 GetIndexFromGuid(const FGuid& InGuid) const;

	/** Ask trackers to pin whatever is currently selected */
	void PinSelection();
	/** Ask trackers to pin whatever is currently selected as new ghosts that keep the current settings */
	void PinSelectionWithCurrentSettings();
	/** Like PinSelectionWithCurrentSettings, and the selected skeletal meshes also keep their current poses at their ghost frames */
	void PinSelectionWithCurrentPose();
	/** Ask trackers to unpin whatever is currently selected */
	void UnPinSelection();
	/** Called by trackers when an item gets pinned; ignored if the guid is already pinned */
	void AddPinned(const FPinnedGhost& InPinnedGhost);
	void DeletePinned(int32 Index);
	void DeletePinnedByGuid(const FGuid& InGuid);
	void DeleteAllPinned();
	/** Clear the list without notifying trackers (used on tracker teardown) */
	void ResetPinnedItems();

	/** The settings the new pins keep, or null for pins that follow the current settings, and whether skeletal mesh pins keep their current poses. */
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnPinSelection, TSharedPtr<const FSequencerGhostSettings>, bool);
	FOnPinSelection OnPinSelection;

	DECLARE_MULTICAST_DELEGATE(FOnUnPinSelection);
	FOnUnPinSelection OnUnPinSelection;

	DECLARE_MULTICAST_DELEGATE_OneParam(FOnDeletePinned, FGuid);
	FOnDeletePinned OnDeletePinned;

	DECLARE_MULTICAST_DELEGATE(FOnDeleteAllPinned);
	FOnDeleteAllPinned OnDeleteAllPinned;

protected:
	/** Notifies listeners of a changed property and saves the config. */
	void NotifyPropertyChanged(FName PropertyName);

	TArray<FPinnedGhost> PinnedGhosts;
};
