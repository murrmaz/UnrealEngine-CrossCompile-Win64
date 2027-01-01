// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "InterchangePresetProjectSettings.h"
#include "InterchangeProjectSettings.h"
#include "InterchangeEngineLogPrivate.h"
#include "InterchangePipelineBase.h"
#include "InterchangePipelineUtilities.h"
#include "InterchangeTranslatorBase.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "StructUtils/InstancedStruct.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(InterchangePresetProjectSettings)

FInterchangeImportPresetAssetSettings::FInterchangeImportPresetAssetSettings()
	: TimeStamp{ FDateTime::UtcNow() }
{
}

FInterchangeImportPresetAssetSettings::FInterchangeImportPresetAssetSettings(const FSoftObjectPath& ObjectPath, EInterchangeImportPreset Value)
	: PresetAsset{ ObjectPath }
	, TimeStamp{ FDateTime::UtcNow() }
	, ShowDialogOn{ Value }
{
}

const FSoftObjectPath& FInterchangeImportPresetAssetSettings::GetPresetAsset() const
{
	return PresetAsset;
}

void FInterchangeImportPresetAssetSettings::SetPresetAsset(const FSoftObjectPath& Path)
{
	if (PresetAsset == Path)
	{
		return;
	}
	PresetAsset = Path;
	TimeStamp = FDateTime::UtcNow();
}

EInterchangeImportPreset FInterchangeImportPresetAssetSettings::GetShowDialogOn() const
{
	return ShowDialogOn;
}

void FInterchangeImportPresetAssetSettings::SetShowDialogOn(EInterchangeImportPreset Value)
{
	if (ShowDialogOn == Value)
	{
		return;
	}
	ShowDialogOn = Value;
	TimeStamp = FDateTime::UtcNow();
}

FName UInterchangePresetProjectSettings::GetContainerName() const
{
	return TEXT("Project");
}

void UInterchangePresetProjectSettings::PostInitProperties()
{
	Super::PostInitProperties();
	SetFlags(RF_Transactional);
}

#if WITH_EDITOR
void UInterchangePresetProjectSettings::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	const FName PropertyName = PropertyChangedEvent.MemberProperty ? PropertyChangedEvent.MemberProperty->GetFName() : NAME_None;

	// Deleting or renaming a profile can leave the editor settings' "Used Preset Group" pointing at a profile
	// that no longer exists. Re-validate it so it falls back to the Default profile.
	if (PropertyName == GET_MEMBER_NAME_CHECKED(UInterchangePresetProjectSettings, Profiles))
	{
		if (UInterchangeEditorSettings* EditorSettings = GetMutableDefault<UInterchangeEditorSettings>())
		{
			EditorSettings->UpdateUsedPresetGroupName();
			EditorSettings->SaveConfig();
		}
	}
}
#endif

void UInterchangePresetProjectSettings::PostReloadConfig(FProperty* PropertyThatWasLoaded)
{
	Super::PostReloadConfig(PropertyThatWasLoaded);
	OnSettingsReloadedDelegate.Broadcast();

	if (UInterchangeEditorSettings* EditorSettings = GetMutableDefault<UInterchangeEditorSettings>())
	{
		EditorSettings->UpdateUsedPresetGroupName();
	}
}

UInterchangePresetProjectSettings::FOnSettingsReloaded& UInterchangePresetProjectSettings::OnSettingsReloaded()
{
	return OnSettingsReloadedDelegate;
}

bool UInterchangePresetProjectSettings::IsValidProfileIndex(int32 Index) const
{
	return Index == INDEX_NONE || Profiles.IsValidIndex(Index);
}

bool UInterchangePresetProjectSettings::IsProfileActive(int32 Index) const
{
	return ActiveProfileIndex == Index;
}

FInterchangeImportPresetProfile& UInterchangePresetProjectSettings::GetProfile(int32 Index)
{
	return Profiles.IsValidIndex(Index) ? Profiles[Index] : DefaultProfile;
}

const FInterchangeImportPresetProfile& UInterchangePresetProjectSettings::GetProfile(int32 Index) const
{
	return Profiles.IsValidIndex(Index) ? Profiles[Index] : DefaultProfile;
}

FInterchangeImportPresetProfile& UInterchangePresetProjectSettings::GetProfile(const FString& Name)
{
	return const_cast<FInterchangeImportPresetProfile&>(std::as_const(*this).GetProfile(Name));
}

const FInterchangeImportPresetProfile& UInterchangePresetProjectSettings::GetProfile(const FString& Name) const
{
	for (const FInterchangeImportPresetProfile& Profile : Profiles)
	{
		if (Profile.ProfileName == Name)
		{
			return Profile;
		}
	}

	return DefaultProfile;
}

FInterchangeImportPresetProfile& UInterchangePresetProjectSettings::GetActiveProfile()
{
	return GetProfile(ActiveProfileIndex);
}

const FInterchangeImportPresetProfile& UInterchangePresetProjectSettings::GetActiveProfile() const
{
	return GetProfile(ActiveProfileIndex);
}

void UInterchangePresetProjectSettings::SetActiveProfile(int32 Index)
{
	ActiveProfileIndex = IsValidProfileIndex(Index) ? Index : INDEX_NONE;
}

void UInterchangePresetProjectSettings::AddPresetToDefault(const FInterchangeImportPresetAssetSettings& Preset)
{
	DefaultProfile.PresetAssets.Emplace(Preset);
}

bool UInterchangePresetProjectSettings::AddPresetToProfile(const FInterchangeImportPresetAssetSettings& Preset, int32 Index)
{
	int32 Result = INDEX_NONE;
	if (Profiles.IsValidIndex(Index))
	{
		Result = Profiles[Index].PresetAssets.Emplace(Preset);
	}
	return Result != INDEX_NONE;
}

bool UInterchangePresetProjectSettings::ResolvePipelinesFromTranslator(const UInterchangeTranslatorBase* Translator, bool bImportScene, TArray<UInterchangePipelineBase*>& OutPresetPipelines) const
{
	const UInterchangeEditorSettings* EditorSettings = GetDefault<UInterchangeEditorSettings>();
	if (!EditorSettings || !Translator)
	{
		return false;
	}

	const FInterchangeImportPresetProfile& UsedProfile = GetProfile(EditorSettings->GetUsedPresetGroupName().ToString());
	const EImportPresetType ImportType = bImportScene ? EImportPresetType::LevelImport : EImportPresetType::AssetImport;

	for (const FInterchangeImportPresetAssetSettings& PresetAssetSettings : UsedProfile.PresetAssets)
	{
		UInterchangeImportPresetAsset* PresetAsset = Cast<UInterchangeImportPresetAsset>(PresetAssetSettings.GetPresetAsset().TryLoad());
		if (!PresetAsset || !PresetAsset->IsEditable())
		{
			continue;
		}

		// Only consider presets that target this import type.
		if (!EnumHasAnyFlags(PresetAsset->ImportType, ImportType))
		{
			continue;
		}

		// If the preset declares a translator class, make sure it matches the one we're importing with.
		if (UClass* PresetTranslatorClass = PresetAsset->GetTranslatorClassPath().TryLoadClass<UInterchangeTranslatorBase>())
		{
			if (!Translator->IsA(PresetTranslatorClass))
			{
				continue;
			}
		}
		// The Preset asset's translator class cannot be loaded. Not part of the project. Skip.
		else
		{
			continue;
		}

		TArray<UObject*> PresetPipelineObjects;
		if (!PresetAsset->GetPipelineObjects(PresetPipelineObjects))
		{
			continue;
		}

		for (UObject* PresetPipelineObject : PresetPipelineObjects)
		{
			if (UInterchangePipelineBase* PresetPipelineBase = UE::Interchange::FInterchangePipelineUtilities::GetPipelineBase(PresetPipelineObject))
			{
				if (UInterchangePipelineBase* GeneratedPipeline = DuplicateObject<UInterchangePipelineBase>(PresetPipelineBase, GetTransientPackage()))
				{
					OutPresetPipelines.Add(GeneratedPipeline);
				}
			}
		}

		if (!OutPresetPipelines.IsEmpty())
		{
			return true;
		}
	}

	UE_LOGF(LogInterchangeEngine, Warning, "Couldn't resolve Pipelines for the Profile %ls.", *UsedProfile.ProfileName);
	return false;
}

bool UInterchangePresetProjectSettings::ResolveBuildSettingsFromTranslatorInternal(const UInterchangeTranslatorBase* Translator, UClass* Class, bool bImportScene, FInstancedStruct& OutBuildSettings) const
{
	const UInterchangeEditorSettings* EditorSettings = GetDefault<UInterchangeEditorSettings>();
	if (!EditorSettings || !Translator || !Class)
	{
		return false;
	}

	const FInterchangeImportPresetProfile& UsedProfile = GetProfile(EditorSettings->GetUsedPresetGroupName().ToString());
	const EImportPresetType ImportType = bImportScene ? EImportPresetType::LevelImport : EImportPresetType::AssetImport;

	for (const FInterchangeImportPresetAssetSettings& PresetAssetSettings : UsedProfile.PresetAssets)
	{
		UInterchangeImportPresetAsset* PresetAsset = Cast<UInterchangeImportPresetAsset>(PresetAssetSettings.GetPresetAsset().TryLoad());
		if (!PresetAsset || !PresetAsset->IsEditable())
		{
			continue;
		}

		// Only consider presets that target this import type.
		if (!EnumHasAnyFlags(PresetAsset->ImportType, ImportType))
		{
			continue;
		}

		// If the preset declares a translator class, make sure it matches the one we're importing with.
		if (UClass* PresetTranslatorClass = PresetAsset->GetTranslatorClassPath().TryLoadClass<UInterchangeTranslatorBase>())
		{
			if (!Translator->IsA(PresetTranslatorClass))
			{
				continue;
			}
		}
		// The Preset asset's translator class cannot be loaded. Not part of the project. Skip.
		else
		{
			continue;
		}

		if (PresetAsset->GetBuildSettings(Class, OutBuildSettings))
		{
			return true;
		}
	}

	UE_LOGF(LogInterchangeEngine, Warning, "Couldn't resolve BuildSettings for the Profile %ls.", *UsedProfile.ProfileName);
	return false;
}

#if WITH_EDITOR
bool UInterchangePresetProjectSettings::ResolveStaticMeshBuildSettingsFromTranslator(const UInterchangeTranslatorBase* Translator, bool bImportScene, FMeshBuildSettings& OutBuildSettings, FMeshNaniteSettings& OutNaniteSettings) const
{
	if (FInstancedStruct Settings; ResolveBuildSettingsFromTranslatorInternal(Translator, UStaticMesh::StaticClass(), bImportScene, Settings))
	{
		if (const FInterchangeStaticMeshBuildSettings* MeshSettings = Settings.GetPtr<FInterchangeStaticMeshBuildSettings>())
		{
			OutBuildSettings = MeshSettings->BuildSettings;
			OutNaniteSettings = MeshSettings->NaniteSettings;
			return true;
		}
	}

	return false;
}
#endif

bool UInterchangePresetProjectSettings::ResolveSkeletalMeshBuildSettingsFromTranslator(const UInterchangeTranslatorBase* Translator, bool bImportScene, FSkeletalMeshBuildSettings& OutBuildSettings, FMeshNaniteSettings& OutNaniteSettings) const
{	
	if (FInstancedStruct Settings; ResolveBuildSettingsFromTranslatorInternal(Translator, USkeletalMesh::StaticClass(), bImportScene, Settings))
	{
		if (const FInterchangeSkeletalMeshBuildSettings* MeshSettings = Settings.GetPtr<FInterchangeSkeletalMeshBuildSettings>())
		{
			OutBuildSettings = MeshSettings->BuildSettings;
			OutNaniteSettings = MeshSettings->NaniteSettings;
			return true;
		}
	}

	return false;
}

bool UInterchangePresetProjectSettings::IteratePipelineStackFromTranslator(const UInterchangeTranslatorBase* Translator, bool bImportScene, TFunction<void(FName, const TArray<UObject*>&)> IterationFunc) const
{
	using namespace UE::Interchange;

	if (!Translator)
	{
		return false;
	}

	const UInterchangeEditorSettings* EditorSettings = GetDefault<UInterchangeEditorSettings>();
	const FInterchangeImportPresetProfile& UsedProfile = EditorSettings ? GetProfile(EditorSettings->GetUsedPresetGroupName().ToString()) : DefaultProfile;
	const EImportPresetType ImportType = bImportScene ? EImportPresetType::LevelImport : EImportPresetType::AssetImport;

	// Try to find the closest match to the translator's class
	TMap<FName, UInterchangeImportPresetAsset*> FoundPresets;
	for (const FInterchangeImportPresetAssetSettings& PresetAssetSettings : UsedProfile.PresetAssets)
	{
		UInterchangeImportPresetAsset* PresetAsset = Cast<UInterchangeImportPresetAsset>(PresetAssetSettings.GetPresetAsset().TryLoad());
		if (!PresetAsset || !PresetAsset->IsEditable())
		{
			continue;
		}

		// Only consider presets that target this import type.
		if (!EnumHasAnyFlags(PresetAsset->ImportType, ImportType))
		{
			continue;
		}

		// If the preset's translator class can be loaded, make sure it matches the one we're importing with.
		// If not, it means its module is not part of the project. Skip.
		UClass* PresetTranslatorClass = PresetAsset->GetTranslatorClassPath().TryLoadClass<UInterchangeTranslatorBase>();
		if (!PresetTranslatorClass || !Translator->IsA(PresetTranslatorClass))
		{
			continue;
		}

		if (UInterchangeImportPresetAsset** FoundPresetPtr = FoundPresets.Find(PresetAsset->DisplayName))
		{
			UClass* FoundPresetTranslatorClass = (*FoundPresetPtr)->GetTranslatorClassPath().TryLoadClass<UInterchangeTranslatorBase>();
			if (!FoundPresetTranslatorClass->IsChildOf(PresetTranslatorClass))
			{
				(*FoundPresetPtr) = PresetAsset;
			}
		}
		else
		{
			FoundPresets.Add(PresetAsset->DisplayName, PresetAsset);
		}
	}

	for(const TPair<FName, UInterchangeImportPresetAsset*>& Entry : FoundPresets)
	{
		TArray<UObject*> PresetPipelineObjects;
		if (!Entry.Value->GetPipelineObjects(PresetPipelineObjects))
		{
			continue;
		}

		IterationFunc(Entry.Key, PresetPipelineObjects);
	}

	return true;
}

void UInterchangePresetProjectSettings::PostLoadConfig()
{
	const UInterchangePresetProjectSettingsExtension* SettingsExtension = GetDefault<UInterchangePresetProjectSettingsExtension>();
	if(ensure(SettingsExtension) && SettingsExtension->PresetAssets.Num() > 0)
	{
		const TArray<FInterchangeImportPresetAssetSettings>& NewPresetAssetExtensions = SettingsExtension->PresetAssets;
		DefaultProfile.PresetAssets.Reserve(DefaultProfile.PresetAssets.Num() + NewPresetAssetExtensions.Num());
		
		for (const FInterchangeImportPresetAssetSettings& Extension : NewPresetAssetExtensions)
		{
			FInterchangeImportPresetAssetSettings& NewSetting = DefaultProfile.PresetAssets.Add_GetRef(Extension);
			
			// Since the timestamp is used to remove duplicates, reset the time on settings
			// coming from extension plugin's base registration.
			NewSetting.TimeStamp = FDateTime();
		}
	}

	auto RemoveDuplicates = [](FInterchangeImportPresetProfile& Profile) -> void
	{
		TArray<FInterchangeImportPresetAssetSettings>& PresetAssets = Profile.PresetAssets;

		TMap<FSoftObjectPath, int32> PathToIndexMap;
		PathToIndexMap.Reserve(PresetAssets.Num());

		for (int32 Index = 0; Index < PresetAssets.Num(); ++Index)
		{
			int32& ExistingIndex = PathToIndexMap.FindOrAdd(PresetAssets[Index].GetPresetAsset(), Index);
			if (PresetAssets[Index].TimeStamp > PresetAssets[ExistingIndex].TimeStamp)
			{
				ExistingIndex = Index;
			}
		}

		// RemoveAll visits each element once, in order, so the running index matches
		// the position used when picking the winners above.
		int32 Index = 0;
		PresetAssets.RemoveAll(
			[&PathToIndexMap, &Index](const FInterchangeImportPresetAssetSettings& Asset)
			{
				return PathToIndexMap.FindRef(Asset.GetPresetAsset()) != Index++;
			});

		PresetAssets.Shrink();
	};

	RemoveDuplicates(DefaultProfile);

	for (FInterchangeImportPresetProfile& Profile : Profiles)
	{
		RemoveDuplicates(Profile);
	}
}

void UInterchangePresetProjectSettings::IteratePresetAssets(EImportPresetType DesiredImportType, TFunction<void(const FAssetData&, bool)> IterationFunc) const
{
	using namespace UE::Interchange;
	using namespace UE::Interchange::PresetAsset;

	const UInterchangeEditorSettings* EditorSettings = GetDefault<UInterchangeEditorSettings>();
	FString GroupName = EditorSettings->GetUsedPresetGroupName().ToString();

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked< FAssetRegistryModule >(FName("AssetRegistry"));
	IAssetRegistry& AssetRegistry = AssetRegistryModule.Get();

	auto IterateProfile = [&DesiredImportType, &AssetRegistry, &GroupName, &IterationFunc](const FInterchangeImportPresetProfile& Profile) -> void
		{
			const bool bIsSelectedProfile = Profile.ProfileName == GroupName;

			for (const FInterchangeImportPresetAssetSettings& PresetAssetSettings : Profile.PresetAssets)
			{
				FAssetData AssetData = AssetRegistry.GetAssetByObjectPath(PresetAssetSettings.GetPresetAsset(), /*bIncludeOnlyOnDiskAssets = */ false);
				if (!AssetData.IsValid())
				{
					continue;
				}

				int32 ImportTypeAsInt = AssetData.GetTagValueRef<int32>(FRegistryTags::ImportTypeTag);
				{
					const EImportPresetType AssetImportType = static_cast<EImportPresetType>(ImportTypeAsInt);
					if (EnumHasAnyFlags(AssetImportType, DesiredImportType))
					{
						IterationFunc(AssetData, bIsSelectedProfile);
					}
				}
			}
		};

	IterateProfile(DefaultProfile);

	for (const FInterchangeImportPresetProfile& Profile : Profiles)
	{
		IterateProfile(Profile);
	}
}
