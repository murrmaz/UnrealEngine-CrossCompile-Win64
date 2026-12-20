// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"

#include "MediaProfile.generated.h"

#define UE_API MEDIAPROFILE_API

class UMediaProfilePlaybackManager;
class UEngineCustomTimeStep;
class UMediaOutput;
class UMediaSource;
class UTimecodeProvider;

/**
 * A media profile that configures the inputs, outputs, timecode provider and custom time step.
 */
UCLASS(MinimalAPI, BlueprintType)
class UMediaProfile : public UObject
{
	GENERATED_BODY()

public:
	UE_API UMediaProfile(const FObjectInitializer& ObjectInitializer);

	/** The most media sources, and the most media outputs, a media profile can have. */
	static constexpr int32 MaxNumMediaItems = 16;

#if WITH_EDITOR
	DECLARE_MULTICAST_DELEGATE_ThreeParams(FOnMediaItemRemoving, UMediaProfile* /* MediaProfile */, UClass* /* MediaItemType */, int32 /* MediaItemIndex */);

	/**
	 * Called before RemoveMediaSourceWithUndo or RemoveMediaOutputWithUndo removes an item, with UMediaSource or
	 * UMediaOutput as the type.
	 */
	UE_API static FOnMediaItemRemoving& OnMediaItemRemoving();

	DECLARE_MULTICAST_DELEGATE_OneParam(FOnMediaItemsChanged, UMediaProfile* /* MediaProfile */);

	/** Called after one of the add, remove and move functions with undo changed a profile's media sources or media outputs. */
	UE_API static FOnMediaItemsChanged& OnMediaItemsChanged();

	//~ Begin UObject interface
	UE_API virtual void PostEditUndo() override;
	//~ End UObject interface
#endif

protected:

	/** Media sources. */
	UPROPERTY(EditAnywhere, Instanced, Category="Inputs", EditFixedSize, meta=(EditFixedOrder))
	TArray<TObjectPtr<UMediaSource>> MediaSources;

	/** Media outputs. */
	UPROPERTY(EditAnywhere, Instanced, Category="Outputs", EditFixedSize, meta=(EditFixedOrder))
	TArray<TObjectPtr<UMediaOutput>> MediaOutputs;

	/** Override the Engine's Timecode provider defined in the project settings. */
	UPROPERTY(EditAnywhere, Category="Timecode Provider", meta=(DisplayName="Override Project Settings"))
	bool bOverrideTimecodeProvider;

	/** Timecode provider. */
	UPROPERTY(EditAnywhere, Instanced, Category="Timecode Provider", meta=(EditCondition="bOverrideTimecodeProvider"))
	TObjectPtr<UTimecodeProvider> TimecodeProvider;

	/** Override the Engine's Custom time step defined in the project settings. */
	UPROPERTY(EditAnywhere, Category="Genlock", meta=(DisplayName="Override Project Settings"))
	bool bOverrideCustomTimeStep;

	/** Custom time step */
	UPROPERTY(EditAnywhere, Instanced, Category="Genlock", meta=(EditCondition="bOverrideCustomTimeStep"))
	TObjectPtr<UEngineCustomTimeStep> CustomTimeStep;

#if WITH_EDITORONLY_DATA
	/** Stores user defined labels for the profile's media sources, so that users can organize and identify their media sources easier */
	UPROPERTY()
	TArray<FString> MediaSourceLabels;

	/** Stores user defined labels for the profile's media outputs, so that users can organize and identify their media outputs easier */
	UPROPERTY()
	TArray<FString> MediaOutputLabels;
#endif
	
public:
#if WITH_EDITORONLY_DATA
	/**
	 * When the profile is the current profile and modifications made it dirty.
	 * Without re-apply the profile does modification won't take effect.
	 */
	bool bNeedToBeReapplied;
#endif

public:

	/**
	 * Get the media source for the selected proxy.
	 *
	 * @return The media source, or nullptr if not set.
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media Profile")
	UE_API UMediaSource* GetMediaSource(int32 Index) const;

	/**
	 * Sets the media source at the specified index in the profile's list of sources
	 * @param Index The index of the source to set
	 * @param InMediaSource The new media source to set
	 */
	UE_API void SetMediaSource(int32 Index, UMediaSource* InMediaSource);
	
	/**
	 * Get the number of media source.
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media Profile")
	UE_API int32 NumMediaSources() const;

	/**
	 * Gets the index of the specified media source if it was found in the media profile's list of sources
	 * @param MediaSource The media source to get the index of
	 * @return The index of the source in the profile's sources list, or INDEX_NONE if it was not found
	 */
	UE_API int32 FindMediaSourceIndex(UMediaSource* MediaSource) const;
	
#if WITH_EDITOR
	/**
	 * Gets the index of a media source whose label matches the specified label if it was found in the media profile's list of sources
	 * @param InLabel The label of the media source to find
	 * @return The index of the source in the profile's sources list, or INDEX_NONE if it was not found
	 */
	UE_API int32 FindMediaSourceIndexByLabel(const FString& InLabel) const;
#endif

	/**
	 * Adds the specified media source to the profile's list of media sources
	 * @param MediaSource The media source to add
	 */
	UE_API void AddMediaSource(UMediaSource* MediaSource);
	
	/**
	 * Removes the specified media source from the profile's list of sources
	 * @param Index The index of the media source to remove
	 * @return true if the media source was removed
	 */
	UE_API bool RemoveMediaSource(int32 Index);

	/**
	 * Moves the media source at the specified index to the destination index, shifting other media sources down to accommodate
	 * @param CurrentIndex The current index of the media source to move
	 * @param DestIndex The index to put the media source at
	 * @return true if the move occurred, otherwise false
	 */
	UE_API bool MoveMediaSource(int32 CurrentIndex, int32 DestIndex);

#if WITH_EDITOR
	/**
	 * Gets the label for a media source
	 * @param Index The index of the media source
	 * @return The label that has been set for the media source
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media Profile")
	UE_API FString GetLabelForMediaSource(int32 Index);

	/**
	 * Sets the label for a media source
	 * @param Index The index of the media source
	 * @param NewLabel The label to set for the media source
	 */
	UE_API void SetLabelForMediaSource(int32 Index, const FString& NewLabel);
#endif //WITH_EDITOR

	/**
	 * Sets the media source at an index, for scripts: one undo step, and a script error for an index that is not one of the
	 * profile's media sources, for no source, or while the source at that index is open. Create the source with the profile
	 * as its outer, so that it is saved with it.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "SetMediaSource"), Category = "Media Profile")
	UE_API void SetMediaSourceWithUndo(int32 Index, UMediaSource* MediaSource);

#if WITH_EDITOR
	/**
	 * Sets the label the Media Profile editor shows for the media source at an index, for scripts: one undo step, and a script
	 * error for an index that is not one of the profile's media sources. A label another media source already has gets a number
	 * added. Editor only.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "SetLabelForMediaSource"), Category = "Media Profile")
	UE_API void SetLabelForMediaSourceWithUndo(int32 Index, const FString& NewLabel);

	/**
	 * Adds a media source at the end of the profile's list, as the Add button of the Media Profile editor does: one undo
	 * step. No media source adds an empty slot. Create the source with the profile as its outer, so that it is saved with
	 * it. When the profile is the current media profile, the project's media source proxies follow its number of media
	 * sources and the Media Profile project settings are saved; another profile takes its proxies when it becomes the
	 * current one. Returns the index of the new slot. A script error when the profile already has MaxNumMediaItems
	 * media sources, or when the project settings could not be saved. Editor only.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "AddMediaSource"), Category = "Media Profile")
	UE_API int32 AddMediaSourceWithUndo(UMediaSource* MediaSource);

	/**
	 * Removes the media source at an index, as Delete in the Media Profile editor does: one undo step, and a source that is open is closed.
	 * When the profile is the current media profile, the project's media source proxies follow its number of media
	 * sources and the Media Profile project settings are saved. A script error for an index that is not one of the
	 * profile's media sources, or when the project settings could not be saved. Editor only.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "RemoveMediaSource"), Category = "Media Profile")
	UE_API void RemoveMediaSourceWithUndo(int32 Index);

	/**
	 * Moves the media source at an index to another index, as a drag in the Media Profile editor does: one undo step.
	 * The media sources between the two indexes shift by one. Returns false, with a script error, when either index is
	 * not one of the profile's media sources. Editor only.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "MoveMediaSource"), Category = "Media Profile")
	UE_API bool MoveMediaSourceWithUndo(int32 CurrentIndex, int32 DestIndex);
#endif //WITH_EDITOR
	
	/**
	 * Get the media output for the selected proxy.
	 *
	 * @return The media output, or nullptr if not set.
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media Profile")
	UE_API UMediaOutput* GetMediaOutput(int32 Index) const;

	/**
		 * Sets the media output at the specified index in the profile's list of outputs
		 * @param Index The index of the output to set
		 * @param InMediaOutput The new media output to set
		 */
	UE_API void SetMediaOutput(int32 Index, UMediaOutput* InMediaOutput);
	
	/**
	 * Get the number of media output.
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media Profile")
	UE_API int32 NumMediaOutputs() const;

	/**
	 * Gets the index of the specified media output if it was found in the media profile's list of outputs
	 * @param MediaOutput The media output to get the index of
	 * @return The index of the output in the profile's output list, or INDEX_NONE if it was not found
	 */
	UE_API int32 FindMediaOutputIndex(UMediaOutput* MediaOutput) const;
	
#if WITH_EDITOR
	/**
	 * Gets the index of a media output with the specified label if it was found in the media profile's list of outputs
	 * @param InLabel The label of the media output to find
	 * @return The index of the output in the profile's output list, or INDEX_NONE if it was not found
	 */
	UE_API int32 FindMediaOutputIndexByLabel(const FString& InLabel) const;
#endif

	/**
	 * Adds the specified media output to the profile's list of media outputs
	 * @param MediaOutput The media output to add
	 */
	UE_API void AddMediaOutput(UMediaOutput* MediaOutput);
	
	/**
	 * Removes the specified media output from the profile's list of outputs
	 * @param Index The index of the media output to remove
	 * @return true if the media output was removed
	 */
	UE_API bool RemoveMediaOutput(int32 Index);

	/**
	 * Moves the media output at the specified index to the destination index, shifting other media outputs down to accommodate
	 * @param CurrentIndex The current index of the media output to move
	 * @param DestIndex The index to put the media output at
	 * @return true if the move occurred, otherwise false
	 */
	UE_API bool MoveMediaOutput(int32 CurrentIndex, int32 DestIndex);
	
#if WITH_EDITOR
	/**
	 * Gets the label for a media output
	 * @param Index The index of the media output
	 * @return The label that has been set for the media output
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media Profile")
	UE_API FString GetLabelForMediaOutput(int32 Index);

	/**
	 * Sets the label for a media output
	 * @param Index The index of the media output
	 * @param NewLabel The label to set for the media output
	 */
	UE_API void SetLabelForMediaOutput(int32 Index, const FString& NewLabel);
#endif //WITH_EDITOR

	/**
	 * Sets the media output at an index, for scripts: one undo step, and a script error for an index that is not one of the
	 * profile's media outputs, for no output, or while the output at that index has a capture. Create the output with the
	 * profile as its outer, so that it is saved with it.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "SetMediaOutput"), Category = "Media Profile")
	UE_API void SetMediaOutputWithUndo(int32 Index, UMediaOutput* MediaOutput);

#if WITH_EDITOR
	/**
	 * Sets the label the Media Profile editor shows for the media output at an index, for scripts: one undo step, and a script
	 * error for an index that is not one of the profile's media outputs. A label another media output already has gets a number
	 * added. Editor only.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "SetLabelForMediaOutput"), Category = "Media Profile")
	UE_API void SetLabelForMediaOutputWithUndo(int32 Index, const FString& NewLabel);

	/**
	 * Adds a media output at the end of the profile's list, as the Add button of the Media Profile editor does: one undo
	 * step. No media output adds an empty slot. Create the output with the profile as its outer, so that it is saved with
	 * it. When the profile is the current media profile, the project's media output proxies follow its number of media
	 * outputs and the Media Profile project settings are saved; another profile takes its proxies when it becomes the
	 * current one. Returns the index of the new slot. A script error when the profile already has MaxNumMediaItems
	 * media outputs, or when the project settings could not be saved. Editor only.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "AddMediaOutput"), Category = "Media Profile")
	UE_API int32 AddMediaOutputWithUndo(UMediaOutput* MediaOutput);

	/**
	 * Removes the media output at an index, as Delete in the Media Profile editor does: one undo step, and a capture of the output is stopped.
	 * When the profile is the current media profile, the project's media output proxies follow its number of media
	 * outputs and the Media Profile project settings are saved. A script error for an index that is not one of the
	 * profile's media outputs, or when the project settings could not be saved. Editor only.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "RemoveMediaOutput"), Category = "Media Profile")
	UE_API void RemoveMediaOutputWithUndo(int32 Index);

	/**
	 * Moves the media output at an index to another index, as a drag in the Media Profile editor does: one undo step.
	 * The media outputs between the two indexes shift by one. Returns false, with a script error, when either index is
	 * not one of the profile's media outputs. Editor only.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "MoveMediaOutput"), Category = "Media Profile")
	UE_API bool MoveMediaOutputWithUndo(int32 CurrentIndex, int32 DestIndex);
#endif //WITH_EDITOR
	
	/**
	 * Get the timecode provider.
	 *
	 * @return The timecode provider, or nullptr if not set.
	 */
	UE_API UTimecodeProvider* GetTimecodeProvider() const;

	/**
	 * Get the custom time step.
	 *
	 * @return The custom time step, or nullptr if not set.
	 */
	UE_API UEngineCustomTimeStep* GetCustomTimeStep() const;

	/** Resets and applies the media profile's timecode to the engine if it is set to override the project settings timecode */
	UE_API void ApplyTimecodeProvider();

	/** Resets and applies the media profile's custom time step to the engine if it is set to override the project settings timecode */
	UE_API void ApplyCustomTimeStep();
	
public:

	/**
	 * Apply the media profile.
	 * Will change the engine's timecode provider & custom time step and redirect the media profile source/output proxy for the correct media source/output.
	 */
	UE_API virtual void Apply();

	/**
	 * Reset the media profile.
	 * Will reset the engine's timecode provider & custom time step and redirect the media profile source/output proxy for no media source/output.
	 */
	UE_API virtual void Reset();

	/**
	 * Applies the media profile again, for scripts: its media sources and outputs to the media proxies, then its timecode
	 * provider and custom time step to the engine. A change to the timecode provider or the custom time step of the
	 * current media profile only reaches the engine once it is applied.
	 * Nothing is told that the current media profile changed: what already plays a media proxy, a Media Bundle for example,
	 * keeps playing the media it opened.
	 * In the editor, outside a play session, the project's media proxies first take the media profile's numbers of media
	 * sources and media outputs, as when it is made the current media profile.
	 * A script error is raised if the media profile is not the current media profile, if it has more media sources or
	 * media outputs than MaxNumMediaItems, or if it still does not have as many as there are media proxies, since applying
	 * it would resize it.
	 */
	UFUNCTION(meta = (PythonCallable, ScriptName = "Apply"), Category = "Media Profile")
	UE_API void ApplyForScript();

	/**
	 * Update the number of sources and outputs to the number to proxies.
	 */
	UE_API void FixNumSourcesAndOutputs();

	/** Gets the playback manager to use for playback of this profile's media sources and outputs */
	UFUNCTION(meta = (PythonCallable), Category = "Media Profile")
	UE_API UMediaProfilePlaybackManager* GetPlaybackManager() const;
	
private:

	UE_API void ResetTimecodeProvider();
	UE_API void ResetCustomTimeStep();
	UE_API void SendAnalytics() const;

private:

	/** Applied Timecode provider, cached to reset the previous value. */
	bool bTimecodeProvideWasApplied;
	UPROPERTY(Transient)
	TObjectPtr<UTimecodeProvider> AppliedTimecodeProvider;
	UPROPERTY(Transient)
	TObjectPtr<UTimecodeProvider> PreviousTimecodeProvider;

	/** Applied Custom time step, cached to reset the previous value. */
	bool bCustomTimeStepWasApplied;
	UPROPERTY(Transient)
	TObjectPtr<UEngineCustomTimeStep> AppliedCustomTimeStep;
	UPROPERTY(Transient)
	TObjectPtr<UEngineCustomTimeStep> PreviousCustomTimeStep;

	/** Playback manager with maintains any necessary objects to support playback of the profile's media sources and outputs */
	UPROPERTY(Transient, Instanced)
	TObjectPtr<UMediaProfilePlaybackManager> PlaybackManager;

	/** Allows the LLH handler to directly read/write protected fields for session serialization. */
	friend class FLiveLinkHubMediaProfileHandler;
};

#undef UE_API
