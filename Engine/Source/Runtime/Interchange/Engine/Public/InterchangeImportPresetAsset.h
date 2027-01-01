// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "InterchangeTranslatorBase.h"

#include "Containers/Array.h"
#include "Engine/EngineTypes.h"
#include "StructUtils/InstancedStruct.h"
#include "Templates/SubclassOf.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"
#include "UObject/ObjectPtr.h"

#include "InterchangeImportPresetAsset.generated.h"

class UInterchangePipelineBase;
class UInterchangeTranslatorBase;
class UInterchangeTranslatorSettings;

namespace UE::Interchange::PresetAsset
{
	enum class ELoadedStatus : uint8
	{
		NotLoaded                      = 0x00,
		CachesProcessed                = 0x01,
		TranslatorClassValid           = 0x02,
		TranslatorSettingsClassValid   = 0x04,
		TranslatorSettingsCacheValid   = 0x08,
		PipelineObjectClassesValid     = 0x10,
		PipelineObjectCachesValid      = 0x20,
		LoadSuccessful                 = CachesProcessed | TranslatorClassValid | TranslatorSettingsClassValid | TranslatorSettingsCacheValid | PipelineObjectClassesValid | PipelineObjectCachesValid,
	};
	ENUM_CLASS_FLAGS(ELoadedStatus)

	class FImportPresetCustomization;
}

#define UE_API INTERCHANGEENGINE_API

namespace UE::Interchange::PresetAsset
{
	class FRegistryTags
	{
	public:
		UE_API static FName TranslatorClassTag;
		UE_API static FName DisplayNameTag;
		UE_API static FName ImportTypeTag;
		UE_API static FName AssetTypeTag;
	};
}

UENUM(meta = (Bitflags))
enum class EImportPresetType : uint8
{
	AssetImport = 0x01,
	LevelImport = 0x02,
	BothTypes	= AssetImport | LevelImport,
};
ENUM_CLASS_FLAGS(EImportPresetType)

#if WITH_EDITOR
USTRUCT(BlueprintType)
struct FInterchangeStaticMeshBuildSettings
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings, meta = (ShowOnlyInnerProperties))
	FMeshBuildSettings BuildSettings;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = NaniteSettings, meta = (ShowOnlyInnerProperties))
	FMeshNaniteSettings NaniteSettings;
};
#endif

USTRUCT(BlueprintType)
struct FInterchangeSkeletalMeshBuildSettings
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = BuildSettings, meta = (ShowOnlyInnerProperties))
	FSkeletalMeshBuildSettings BuildSettings;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = NaniteSettings, meta = (ShowOnlyInnerProperties))
	FMeshNaniteSettings NaniteSettings;
};

UCLASS(BlueprintType, Blueprintable, editinlinenew, MinimalAPI)
class UInterchangeImportPresetAsset : public UObject
{
	GENERATED_BODY()

	friend UE::Interchange::PresetAsset::FImportPresetCustomization;

public:
	UInterchangeImportPresetAsset() {}

	// Begin UObject interface
	/**
	 * Adds 4 asset registry tags:
	 *  "TranslatorClass"  with the preset's translator class path
	 *  "DisplayName"  with the value of the preset's DiaplayName property
	 *  "ImportType"  with the value of the preset's ImportType enum as an int32
	 *  "AssetType"  with the value of the preset's TranslatorAssetType enum as an int32
	 * to enable registry-level filtering of presets on those criteria without loading the asset.
	 */
	UE_API virtual void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
	
	/**
	 * Reconstructs all transient state from persisted data: resolves class paths to UClass
	 * pointers, deserializes translator settings from cached JSON, and rebuilds pipeline
	 * objects from cached strings. Tracks granular load status via ELoadedStatus flags —
	 * if any step fails, IsEditable() returns false.
	 */
	UE_API virtual void PostLoad() override;
	
	/**
	 * Serializes transient translator settings and pipeline objects back into their cached
	 * persistent forms (JSON string and string array respectively) before saving to disk.
	 * Skips CDOs and archetypes.
	 */
	UE_API virtual void PreSave(FObjectPreSaveContext SaveContext) override;

#if WITH_EDITOR
	/** Records the order of ImportPipelines before it is edited in the details panel. */
	UE_API virtual void PreEditChange(FProperty* PropertyAboutToChange) override;

	/**
	 * Keeps ImportPipelineClassPaths and CachedPipelines in the same order as ImportPipelines
	 * when the user reorders the latter in the details panel (EPropertyChangeType::ArrayMove).
	 */
	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

	UE_API virtual void Serialize(FArchive& Ar) override;
	// End UObject interface

	/**
	 * Copy all members of the source into the current one
	 * @note Use only on a newly created preset asset.
	 * @return false if the source preset asset is null or not editable, the asset has not been newly created
	 * the source's translator class cannot be set or the copy of pipeline objects failed.
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool DeepCopy(const UInterchangeImportPresetAsset* SourcePreset);

	/**
	 * Sets the translator class for this preset.
	 * One-shot operation — once set, the translator class cannot be changed if different from UInterchangeTranslatorBase.
	 * Set the class of the UInterchangeTranslatorSettings associated with the translator class if any.
	 * Returns false if InTranslatorClass is null or HasTranslatorClassSet returns true.
	 * @note: A transient translator settings object is automatically created if applicable.
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool SetTranslatorClass(TSubclassOf<UInterchangeTranslatorBase> InTranslatorClass);

	/**
	 * Replaces current translator settings with a duplicate of the provided settings.
	 * Returns false if
	 *    - No TranslatorClass is set or TranslatorClass is an abstract class, i.e. UInterchangeTranslatorBase 
	 *    - Input class of InTranslatorSettings does not match the class associated with the translator class
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool SetTranslatorSettings(const UInterchangeTranslatorSettings* InTranslatorSettings);

	/**
	 * Checks whether a pipeline can be added by verifying no existing pipeline of the
	 * same class is already present. Enforces the one-pipeline-per-class constraint.
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	bool CanAddPipelineObject(const UObject* InPipelineObject)
	{
		return CanAddPipelineObject(InPipelineObject, nullptr);
	}

	/**
	 * Add the class of the incoming pipeline asset to the array of pipeline classes
	 * Add a copy of the incoming pipeline asset to the transient array of pipelines
	 * @note A preset cannot have more than one pipeline of the same class
	 * @return index of newly added pipeline.
	 * @return INDEX_NONE if FPresetAssetUtilities::IsAnInterchangePipeline or CanAddPipelineObject return false
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API int32 AddPipelineObject(const UObject* InPipelineObject);

	/**
	 * Add an array of pipeline objects
	 * @return true if at least one pipeline object was added, false otherwise.
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool AddPipelineObjects(const TArray<UObject*>& InPipelineObjects);

	/**
	 * Replace the existing array of pipeline objects with the incoming one
	 * @return true if at least one pipeline object was added, false otherwise.
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	bool SetPipelineObjects(const TArray<UObject*>& InPipelineObjects)
	{
		RemoveAllPipelineObjects();
		return AddPipelineObjects(InPipelineObjects);
	}

	/**
	 * Inserts a pipeline at a specific index, shifting existing entries down.
	 * Same duplication, validation, and caching behavior as AddPipelineObject().
	 * @param PipelineIndex : Index to insert at.
	 * @return false if PipelineIndex is out of range of current array of pipeline objects or
	 *    FPresetAssetUtilities::IsAnInterchangePipeline or CanAddPipelineObject return false
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool InsertPipelineObjectAt(int32 PipelineIndex, const UObject* InPipelineObject);

	/**
	 * Replaces the pipeline at the given index with a duplicate of the provided pipeline.
	 * Overwrites in-place (no shifting).
	 */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool ReplacePipelineObjectAt(int32 PipelineIndex, const UObject* InPipelineObject);

	/** Removes a pipeline at the given index. */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool RemovePipelineObject(int32 PipelineIndex);

	/** Empties all three parallel arrays. */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool RemoveAllPipelineObjects();

	/** Returns true if the asset's caches were successfully loaded. */
	UFUNCTION(BlueprintCallable, Category = "ImportPresetAsset")
	UE_API bool IsEditable() const;

	const FSoftClassPath& GetTranslatorClassPath() const
	{
		return TranslatorSoftClassPath;
	}

	/**
	 * Returns true if TranslatorClass is a valid class path and it is different from UInterchangeTranslatorBase.
	 * @note: A TranslatorClass set to UInterchangeTranslatorBase is valid and considered overridable.
	 */
	UE_API bool HasTranslatorClassSet() const;

	EInterchangeTranslatorAssetType GetTranslatorAssetType()
	{
		return TranslatorAssetType;
	}

	const FSoftClassPath& GetTranslatorSettingsClass() const
	{
		return TranslatorSettingsSoftClassPath;
	}

	const UInterchangeTranslatorSettings* GetTranslatorSettings() const
	{
		return IsEditable() ? TranslatorSettings.Get() : nullptr;
	}

	UInterchangeTranslatorSettings* GetTranslatorSettings()
	{
		return IsEditable() ? TranslatorSettings.Get() : nullptr;
	}

	bool GetPipelineObjects(TArray<UObject*>& OutPipelineObjects) const
	{
		if (IsEditable())
		{
			OutPipelineObjects = ImportPipelines;
			return true;
		}

		return  false;
	}

	int32 GetPipelineObjectCount() const
	{
		if (IsEditable())
		{
			const int32 PipelineCount = ImportPipelineSoftClassPaths.Num();
			return PipelineCount;
		}

		return 0;
	}

	const TArray<FSoftClassPath>& GetPipelineObjectClasses() const
	{
		return  ImportPipelineSoftClassPaths;
	}

	const FSoftClassPath& GetPipelineObjectClassFromIndex(int32 Index) const
	{
		static FSoftClassPath UndefinedClass;
		return  IsEditable() && ImportPipelineSoftClassPaths.IsValidIndex(Index) ? ImportPipelineSoftClassPaths[Index] : UndefinedClass;
	}

	const UObject* GetPipelineObjectFromIndex(int32 Index) const
	{
		return  IsEditable() && ImportPipelines.IsValidIndex(Index) ? ImportPipelines[Index] : nullptr;
	}

	UObject* GetPipelineObjectFromIndex(int32 Index)
	{
		return  IsEditable() && ImportPipelines.IsValidIndex(Index) ? ImportPipelines[Index] : nullptr;
	}

	bool HasBuildSettings(UClass* ObjectClass) const
	{
		if (!IsEditable() || !ObjectClass)
		{ 
			return false;
		}

		return BuildSettings.Contains(FSoftClassPath::GetOrCreateIDForClass(ObjectClass));
	}

	UE_API void GetClassesWithBuildSettings(TArray<UClass*>& Classes) const;
	UE_API bool GetBuildSettings(UClass* ObjectClass, FInstancedStruct& OutBuildSettings) const;
	UE_API bool SetBuildSettings(UClass* ObjectClass, const FInstancedStruct& InBuildSettings);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "ImportPresetAsset", meta = (DisplayBefore = "TranslatorSoftClassPath"))
	FName DisplayName = NAME_None;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "ImportPresetAsset", meta = (DisplayAfter = "TranslatorSettingsSoftClassPath"))
	EImportPresetType ImportType = EImportPresetType::AssetImport;

	UPROPERTY(VisibleAnywhere, Category = "ImportPresetAsset", NoClear, meta = (EditCondition = "false"))
	EInterchangeTranslatorAssetType TranslatorAssetType = EInterchangeTranslatorAssetType::None;

protected:

	/** In case of new BuildSettings need to be added to a preset asset, this function should be overridden in derived classes */
	UE_API virtual void InitializeBuildSettings();

private:
	/**
	 * Serializes TranslatorSettings to a JSON string under the "TranslatorSettingsProps" key.
	 */
	void CacheTranslatorSettings();
	
	/**
	 * Deserializes CachedTranslatorSettings JSON back into the TranslatorSettings UObject.
	 * Sets TranslatorSettingsCacheValid on success and clears the cached string.
	*/
	void LoadTranslatorSettingsFromCache();

	/**
	 * Iterates all pipelines and serializes each to its CachedPipelines string entry.
	 * Validates that all three parallel arrays have matching counts.
	 */
	void CachePipelineObjects();

#if WITH_EDITOR
	/**
	 * Reorders ImportPipelineSoftClassPaths, ImportPipelineClassPathStrings and CachedPipelines to follow the order of ImportPipelines.
	 * Entries are matched by pipeline object identity against ImportPipelinesBeforeEdit, because
	 * several pipeline objects can share the same class (e.g. Python pipelines).
	 * Leaves all arrays untouched and logs a warning if an entry cannot be matched.
	 */
	void ReorderCachesToMatchImportPipelines();

	/** Order of ImportPipelines recorded by PreEditChange, consumed by the next ArrayMove. */
	TArray<TWeakObjectPtr<UObject>> ImportPipelinesBeforeEdit;
#endif

	/**
	 * Reconstructs ImportPipelines from CachedPipelines strings. Handles partial failures
	 * gracefully — if some pipelines can't be loaded, sets them to nullptr but continues.
	 * Updates ELoadedStatus flags to capture exactly what succeeded/failed.
	 */
	void LoadPipelinesFromCache();

	UE_API bool CanAddPipelineObject(const UObject* InPipelineObject, const ANSICHAR* InCallerName);

	void ProcessCaches();

	/**
	 * Converts legacy BuildSettings entries that stored a raw FMeshBuildSettings/FSkeletalMeshBuildSettings
	 * directly in the FInstancedStruct into the current FInterchangeStaticMeshBuildSettings/FInterchangeSkeletalMeshBuildSettings
	 */
	void ConvertLegacyBuildSettings();

	/**
	 * Fills the transient FSoftClassPath properties from the persistent FString ones.
	 * Assets saved before the FString properties existed are migrated from the deprecated FSoftClassPath properties.
	 */
	void ResolveSoftClassPathsFromStrings();

	/** Writes the transient FSoftClassPath properties into the persistent FString ones. */
	void StoreSoftClassPathsAsStrings();

	bool CheckPipelineCacheValidity() const
	{
		const int32 PipelineCount = ImportPipelineSoftClassPaths.Num();
		return CachedPipelines.Num() == PipelineCount && ImportPipelines.Num() == PipelineCount;
	}

private:
	friend class UInterchangePresetProjectSettings;

	/** Deprecated persistent class paths. They are only read on load, to be migrated to the FString properties below. */
	UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "Use TranslatorClassPathString instead."))
	FSoftClassPath TranslatorClassPath_DEPRECATED;

	UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "Use TranslatorSettingsClassPathString instead."))
	FSoftClassPath TranslatorSettingsClassPath_DEPRECATED;

	UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "Use ImportPipelineClassPathStrings instead."))
	TArray<FSoftClassPath> ImportPipelineClassPaths_DEPRECATED;

	/** Persistent class paths. Converted to the transient FSoftClassPath properties below in PostLoad, and back in PreSave. */
	UPROPERTY()
	FString TranslatorClassPathString;

	UPROPERTY()
	FString TranslatorSettingsClassPathString;

	UPROPERTY()
	TArray<FString> ImportPipelineClassPathStrings;

	/** Transient in-memory translator's class path. All the logic uses this property. */
	UPROPERTY(VisibleAnywhere, Category = "ImportPresetAsset", Transient, NoClear, meta = (EditCondition = "false"))
	FSoftClassPath TranslatorSoftClassPath;

	/** Transient in-memory translator settings' class path. All the logic uses this property. */
	UPROPERTY(VisibleAnywhere, DisplayName = "Translator Settings", Category = "ImportPresetAsset", Transient, meta = (DisplayAfter = "TranslatorAssetType"))
	FSoftClassPath TranslatorSettingsSoftClassPath;

	/** Transient in-memory pipelines' class paths. All the logic uses this property. */
	UPROPERTY(VisibleAnywhere, DisplayName = "Translator Pipelines", Category = "ImportPresetAsset", Transient, meta = (EditCondition = "false", EditConditionHides))
	TArray<FSoftClassPath> ImportPipelineSoftClassPaths;

	/** Transient in-memory translator's class */
	UPROPERTY(VisibleAnywhere, Category = "ImportPresetAsset", Transient, meta = (EditCondition = "false", EditConditionHides))
	TObjectPtr<UClass> TranslatorClass = nullptr;

	/** Transient in-memory translator settings' class */
	UPROPERTY(VisibleAnywhere, Category = "ImportPresetAsset", Transient, meta = (EditCondition = "false", EditConditionHides))
	TObjectPtr<UInterchangeTranslatorSettings> TranslatorSettings;

	/** Array of transient in-memory pipeline objects */
	UPROPERTY(EditAnywhere, Category = "ImportPresetAsset", Transient)
	TArray<TObjectPtr<UObject>> ImportPipelines;

	UPROPERTY(EditAnywhere, Category = "ImportPresetAsset", EditFixedSize)
	TMap<FSoftClassPath, FInstancedStruct> BuildSettings;

	// Indicates whether PostLoad was called or not
	// The RF_WasLoaded flag cannot be used as it is set on save
	bool bWasLoaded = false;
	mutable UE::Interchange::PresetAsset::ELoadedStatus LoadedStatus = UE::Interchange::PresetAsset::ELoadedStatus::NotLoaded;

	mutable FCustomVersionContainer CachedCustomVersions;
	/**
	 * Array of Json strings generated from pipeline objects in ImportPipelines
	 * This array is part of the preset's serialization in order to rebuild pipeline objects in ImportPipelines
	 */ 
	mutable TArray<FString> CachedPipelines;
	mutable FString CachedTranslatorSettings;
};

#undef UE_API