// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AsyncFunctionResult/AsyncFunctionResult.h"
#include "Containers/Array.h"
#include "Containers/Ticker.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Delegates/IDelegateInstance.h"
#include "Internationalization/Text.h"
#include "MediaErrorInfo.h"
#include "MediaFeatures.h"
#include "MediaSourceInspector.h"
#include "Subsystems/EngineSubsystem.h"
#include "Templates/UniquePtr.h"
#include "UObject/NameTypes.h"
#include "UObject/ObjectMacros.h"
#include "UObject/StrongObjectPtr.h"

#include "MediaSubsystem.generated.h"

class UMediaSource;


/** A registered media player plugin. */
USTRUCT(meta = (PythonType))
struct FMediaPlayerPluginInfo
{
	GENERATED_BODY()

	/** The name a media source or a Media Player uses to request this plugin as its desired player. */
	UPROPERTY(meta = (PythonReadOnly))
	FName Name;

	UPROPERTY(meta = (PythonReadOnly))
	FText DisplayName;

	/** Platform names as in the platform ini files, i.e. "Windows". */
	UPROPERTY(meta = (PythonReadOnly))
	TArray<FString> Platforms;

	UPROPERTY(meta = (PythonReadOnly))
	bool bSupportsRunningPlatform = false;

	/** Without the leading dot. Empty if the plugin does not report them. */
	UPROPERTY(meta = (PythonReadOnly))
	TArray<FString> FileExtensions;

	/** Empty if the plugin does not report them. */
	UPROPERTY(meta = (PythonReadOnly))
	TArray<FString> UriSchemes;

	UPROPERTY(meta = (PythonReadOnly))
	TArray<EMediaFeature> Features;
};


/** How one media player plugin answered a URL. */
USTRUCT(meta = (PythonType))
struct FMediaPlayerPluginPlayability
{
	GENERATED_BODY()

	UPROPERTY(meta = (PythonReadOnly))
	FName PlayerName;

	/** A plugin that does not support the running platform is not asked, and scores 0. */
	UPROPERTY(meta = (PythonReadOnly))
	bool bSupportsRunningPlatform = false;

	/** 0 if the plugin cannot play the URL; higher is more confident. */
	UPROPERTY(meta = (PythonReadOnly))
	int32 ConfidenceScore = 0;

	UPROPERTY(meta = (PythonReadOnly))
	TArray<FText> Warnings;

	/** Why the plugin cannot play the URL, when it says. */
	UPROPERTY(meta = (PythonReadOnly))
	TArray<FText> Errors;
};


/** Which media player plugins can play a URL, and which one opening it would use. */
USTRUCT(meta = (PythonType))
struct FMediaPlayerProbeResult
{
	GENERATED_BODY()

	/** The URL the plugins were asked about. */
	UPROPERTY(meta = (PythonReadOnly))
	FString Url;

	/** Every registered plugin, best candidate first. */
	UPROPERTY(meta = (PythonReadOnly))
	TArray<FMediaPlayerPluginPlayability> Plugins;

	/** The plugin requested by name, or None. A requested plugin is used without asking whether it can play the URL. */
	UPROPERTY(meta = (PythonReadOnly))
	FName DesiredPlayerName;

	/** The plugin opening the URL would use, or None if no plugin would be used. */
	UPROPERTY(meta = (PythonReadOnly))
	FName SelectedPlayerName;
};


/** Completes with what a media player reports about a media source. Fails if the media cannot be opened, with the reasons also in Errors. */
UCLASS(NotBlueprintType, meta = (PythonType))
class UMediaSourceInspectionResult : public UAsyncFunctionResult
{
	GENERATED_BODY()

public:
	UPROPERTY(meta = (PythonReadOnly))
	FMediaSourceInfo Value;

	/** Why the media could not be opened, oldest first; empty unless the inspection failed. */
	UPROPERTY(meta = (PythonReadOnly))
	TArray<FMediaErrorInfo> Errors;

	bool SetValue(const FMediaSourceInfo& InValue)
	{
		return MaybeBroadcastSuccessfulCompletion(FMediaSourceInfo(InValue), Value);
	}
};


/**
 * Lists the media player plugins, tells which of them can play a media and which one opening it would use, and reads what
 * a player reports about a media source.
 * Also registers "stat MediaPlayers", which shows the playback info of every media player with media open.
 */
UCLASS()
class UMediaSubsystem : public UEngineSubsystem
{
	GENERATED_BODY()

public:
	//~ Begin USubsystem
	/** Registers "stat MediaPlayers" once the engine is initialized, in non-Shipping builds. */
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;

	/** Unregisters "stat MediaPlayers". */
	virtual void Deinitialize() override;
	//~ End USubsystem


	/** Every registered media player plugin, including those that do not support the running platform. */
	UFUNCTION(meta = (PythonCallable), Category = "Media|Players")
	TArray<FMediaPlayerPluginInfo> ListPlayerPlugins() const;

	/**
	 * Ask every media player plugin whether it can play a URL.
	 *
	 * @param Url The media URL including its scheme, i.e. "file://D:/Movies/Clip.mp4". Plugins reject a plain file path.
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media|Players")
	FMediaPlayerProbeResult ProbeUrl(const FString& Url) const;

	/**
	 * Ask every media player plugin whether it can play a media source, with the source's options and desired player.
	 * A desired player set on a Media Player is not taken into account.
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media|Players")
	FMediaPlayerProbeResult ProbeSource(const UMediaSource* MediaSource) const;

	/**
	 * Open a media source in a media player of its own, without playing it, and read what the player reports about it.
	 *
	 * @param MediaSource The media source to inspect.
	 * @param PlayerName The media player to open it with, e.g. "ElectraPlayer"; None for the one opening the source would use.
	 * @param TimeoutSeconds How long to wait for the media to open and report its video frame rate and duration. Media that
	 *   opens but does not report them in time completes with what the player reported.
	 * @return Completes with the player that opened the source, its video tracks and their formats, its duration and its start
	 *   timecode. Fails with the reasons the media could not be opened. Null when a script error is raised.
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Media|Players")
	UMediaSourceInspectionResult* InspectSourceAsync(UMediaSource* MediaSource, FName PlayerName = NAME_None, float TimeoutSeconds = 30.0f);

private:
	/**
	 * Adds "stat MediaPlayers" to the engine stats. Called once the engine is initialized, so the stat comes after the
	 * engine's own: UEngine::RemoveEngineStat cannot remove the first stat of the list.
	 */
	void RegisterStatMediaPlayers();

	/** UEngine::RemoveEngineStat must only be called for a registered stat. */
	bool bIsStatMediaPlayersRegistered = false;

	/** Registration waiting for the engine to finish initializing. */
	FDelegateHandle PostEngineInitHandle;

	/** Ticks the inspections and completes the finished ones. Returns false once none is left. */
	bool TickInspections(float InDeltaTime);

	/** Stops the inspections in progress and fails their results. */
	void CancelInspections();

	/** An inspection started from script, with its result. */
	struct FPendingInspection
	{
		TUniquePtr<FMediaSourceInspector> Inspector;
		TStrongObjectPtr<UMediaSourceInspectionResult> Result;
	};

	TArray<FPendingInspection> PendingInspections;

	FTSTicker::FDelegateHandle InspectionTickerHandle;

	/** Set once the subsystem is shutting down, when no inspection may start. */
	bool bIsDeinitializing = false;
};
