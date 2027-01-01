// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Engine/DeveloperSettings.h"
#include "InterchangeFilePickerBase.h"
#include "InterchangeImportPresetAsset.h"
#include "InterchangePipelineConfigurationBase.h"

#include "InterchangePresetProjectSettings.generated.h"

#define UE_API INTERCHANGEENGINE_API

class UInterchangePipelineBase;
class UInterchangeTranslatorBase;
struct FAssetData;
struct FInstancedStruct;

/** Show the options dialog when Interchange imports or reimports. */
UENUM(BlueprintType)
enum class EInterchangeImportPreset : uint8
{
	/** Hide the import/reimport dialog */
	Never,
	/** Only show the import dialog */
	Import,
	/** Only show the reimport dialog */
	Reimport,
	/** Show both import and reimport dialog */
	ImportAndReimport
};

USTRUCT(BlueprintType)
struct FInterchangeImportPresetAssetSettings
{
	GENERATED_BODY()

	UE_API FInterchangeImportPresetAssetSettings();

	UE_API FInterchangeImportPresetAssetSettings(const FSoftObjectPath& ObjectPath, EInterchangeImportPreset Value);

	UE_API const FSoftObjectPath & GetPresetAsset() const;

	UE_API void SetPresetAsset(const FSoftObjectPath& Path);

	UE_API EInterchangeImportPreset GetShowDialogOn() const;

	UE_API void SetShowDialogOn(EInterchangeImportPreset Value);

private:
	friend class UInterchangePresetProjectSettings;

	UPROPERTY(EditAnywhere, Config, Category="Import Preset", meta = (AllowedClasses = "/Script/InterchangeEngine.InterchangeImportPresetAsset"))
	FSoftObjectPath PresetAsset;

	UPROPERTY(Config)
	FDateTime TimeStamp;

	UPROPERTY(EditAnywhere, Config, Category = "Import Preset")
	EInterchangeImportPreset ShowDialogOn = EInterchangeImportPreset::ImportAndReimport;
};

USTRUCT(BlueprintType)
struct FInterchangeImportPresetProfile
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, Config, BlueprintReadWrite, Category="Import Preset")
	FString ProfileName = TEXT("Default");

	UPROPERTY(EditAnywhere, Config, Category="Import Preset")
	TArray<FInterchangeImportPresetAssetSettings> PresetAssets;
};

UCLASS(config = Engine, BlueprintType, meta = (DisplayName = "Interchange Preset"), MinimalAPI)
class UInterchangePresetProjectSettings : public UDeveloperSettings
{
	GENERATED_BODY()

	DECLARE_MULTICAST_DELEGATE(FOnSettingsReloaded);
public:

	virtual FName GetContainerName() const override;

	virtual void PostInitProperties() override;

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

	virtual void PostReloadConfig(FProperty* PropertyThatWasLoaded) override;

	/**
	 * Broadcast after this object's values are reloaded from config (e.g. "Reset to Defaults").
	 * so editor UI can refresh.
	 */
	UE_API FOnSettingsReloaded& OnSettingsReloaded();

	/** True for the Default profile (INDEX_NONE) or any valid Profiles index. */
	UE_API bool IsValidProfileIndex(int32 Index) const;

	UE_API bool IsProfileActive(int32 Index) const;

	/**
	 * Get the profile at Index if it exists otherwise returns the DefaultProfile
	 */
	UE_API FInterchangeImportPresetProfile& GetProfile(int32 Index);
	UE_API const FInterchangeImportPresetProfile& GetProfile(int32 Index) const;

	/**
	 * Get the profile with the given Name if it exists otherwise returns the DefaultProfile
	 */
	UE_API FInterchangeImportPresetProfile& GetProfile(const FString& Name);
	UE_API const FInterchangeImportPresetProfile& GetProfile(const FString& Name) const;

	UE_API FInterchangeImportPresetProfile& GetActiveProfile();
	UE_API const FInterchangeImportPresetProfile& GetActiveProfile() const;

	/** Set the Active profile, if index = INDEX_NONE or out of range DefaultProfile is the Active profile*/
	UE_API void SetActiveProfile(int32 Index = INDEX_NONE);

	UFUNCTION(BlueprintCallable, Category = "Import Preset Per Group")
	UE_API void AddPresetToDefault(const FInterchangeImportPresetAssetSettings& Preset);

	/** Add a preset to the Profile at Index, if Index is out of range returns false*/
	UFUNCTION(BlueprintCallable, Category = "Import Preset Per Group")
	UE_API bool AddPresetToProfile(const FInterchangeImportPresetAssetSettings& Preset, int32 Index);

	/**
	 * Resolve the pipelines stored in the used group preset profile (set in the Editor Settings) that matches the given translator and import type.
	 * On success, fills OutPresetPipelines with transient-package instances and returns true. */
	UFUNCTION(BlueprintCallable, Category = "Import Preset Per Group")
	UE_API bool ResolvePipelinesFromTranslator(const UInterchangeTranslatorBase* Translator, bool bImportScene, TArray<UInterchangePipelineBase*>& OutPresetPipelines) const;

#if WITH_EDITOR
	/**
	 * Resolve the Static Mesh Build Settings stored in the used group preset profile that matches the given translator and import type.
	 * return true if Build Settings and Nanite Settings could be resolved false otherwise*/
	UFUNCTION(BlueprintCallable, Category = "Import Preset Per Group")
	UE_API bool ResolveStaticMeshBuildSettingsFromTranslator(const UInterchangeTranslatorBase* Translator, bool bImportScene, FMeshBuildSettings& OutBuildSettings, FMeshNaniteSettings& OutNaniteSettings) const;
#endif

	/**
	 * Resolve the Skeletal Mesh Build Settings stored in the used group preset profile that matches the given translator and import type.
	 * return true if Build Settings and Nanite Settings could be resolved false otherwise*/
	UFUNCTION(BlueprintCallable, Category = "Import Preset Per Group")
	UE_API bool ResolveSkeletalMeshBuildSettingsFromTranslator(const UInterchangeTranslatorBase* Translator, bool bImportScene, FSkeletalMeshBuildSettings& OutBuildSettings, FMeshNaniteSettings& OutNaniteSettings) const;

	// Temporary method to validate the new project settings against the legacy import dialog
	UE_API bool IteratePipelineStackFromTranslator(const UInterchangeTranslatorBase* Translator, bool bImportScene, TFunction<void(FName, const TArray<UObject*>&)> IterationFunc) const;
	
	/**
	 * Iterate through the Preset assets listed in all the project settings' profiles
	 * The TFunction is called only on the Preset assets matching the desired import type
	 * @param DesiredImportType : Desired import type
	 * @param IterationFunc : Callback with Preset asset as FAssetData and a boolean indicating whether the preset asset
	 *                        is part of the user's group name or not
	 */
	UE_API void IteratePresetAssets(EImportPresetType DesiredImportType, TFunction<void(const FAssetData&, bool)> IterationFunc) const;

	/**
	 * Removes all duplicates and keep the most recent timestamp and add preset asset settings
	 * registered by external translator plugins.
	 * Note: This method should ONLY be called when the LoadConfig of the CDO has been updated from
	 * the BaseEngine.ini file.
	 */
	UE_API void PostLoadConfig();
private:

	bool ResolveBuildSettingsFromTranslatorInternal(const UInterchangeTranslatorBase* Translator, UClass* Class, bool bImportScene, FInstancedStruct& OutBuildSettings) const;

public:

	/** Specifies the class that should be used to define the configuration dialog that Interchange shows when importing an asset in the Content Browser. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Config, Category = "Editor Interface")
	TSoftClassPtr<UInterchangePipelineConfigurationBase> AssetImportDialogClass;

	/** Specifies the class that should be used to define the configuration dialog that Interchange shows when importing into Level. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Config, Category = "Editor Interface")
	TSoftClassPtr<UInterchangePipelineConfigurationBase> SceneImportDialogClass;

	/** This tells Interchange which file picker class to construct when we need to choose a file for a source. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Config, Category = "Editor Interface")
	TSoftClassPtr <UInterchangeFilePickerBase> FilePickerClass;

	/**
	 * Specifies which pipeline class Interchange should use when editor tools import or reimport an asset with base settings.
	 * Unreal Editor depends on this class to be set. You can only edit this property in the .ini file.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, config, Category = "Editor Generic Pipeline Class")
	TSoftClassPtr <UInterchangePipelineBase> GenericPipelineClass;

	/**
	 * Optional, the pipeline asset converters will duplicate to create interchange import data pipeline.
	 * If not set, converters will duplicate a pipeline class CDO of there choice.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, config, Category = "Converters", meta = (AllowedClasses = "/Script/InterchangeCore.InterchangePipelineBase, /Script/InterchangeEngine.InterchangeBlueprintPipelineBase, /Script/InterchangeEngine.InterchangePythonPipelineAsset"))
	FSoftObjectPath ConverterDefaultPipeline;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Config, Category = "Import Preset Per Group")
	FInterchangeImportPresetProfile DefaultProfile;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Config, Category = "Import Preset Per Group")
	TArray<FInterchangeImportPresetProfile> Profiles;

	/** Index into Profiles of the active profile, or INDEX_NONE when the Default profile is active. */
	UPROPERTY(Config)
	int32 ActiveProfileIndex = INDEX_NONE;

	/**
	 * If enabled, both Interchange translators and the legacy import process smooth the edges of static meshes that don't contain smoothing information.
	 * If you have an older project that relies on leaving hard edges by default, you can disable this setting to preserve consistency with older assets.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Config, Category = "General|ImportSettings")
	bool bStaticMeshUseSmoothEdgesIfSmoothingInformationIsMissing = true;

private:

	FOnSettingsReloaded OnSettingsReloadedDelegate;
};

UCLASS(config = Engine, MinimalAPI)
class UInterchangePresetProjectSettingsExtension : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UPROPERTY(Config)
	TArray<FInterchangeImportPresetAssetSettings> PresetAssets;
};

#undef UE_API
