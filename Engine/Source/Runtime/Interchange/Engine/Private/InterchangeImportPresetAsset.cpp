// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "InterchangeImportPresetAsset.h"

#include "InterchangeBlueprintPipelineBase.h"
#include "InterchangeCustomVersion.h"
#include "InterchangeEngineLogPrivate.h"
#include "InterchangePipelineUtilities.h"
#include "InterchangeImportPresetUtilities.h"
#include "InterchangePipelineBase.h"
#include "InterchangePythonPipelineBase.h"
#include "InterchangeTranslatorBase.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "UObject/CoreRedirects.h"
#include "UObject/ObjectSaveContext.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(InterchangeImportPresetAsset)

#define IS_EDITABLE_WITH_RETURN(Func_Name, Return_Value) \
	if (!IsEditable()) \
	{ \
		UE_LOGF(LogInterchangeEngine, Warning, "%s : Failed because the preset is not editable", Func_Name); \
		return Return_Value; \
	}

#define IS_EDITABLE(Func_Name) IS_EDITABLE_WITH_RETURN(Func_Name, false)

namespace UE::Interchange::PresetAsset
{
	void DiscardPipelineObject(UObject* PipelineObject)
	{
		if (PipelineObject)
		{
			PipelineObject->Rename(nullptr, GetTransientPackageAsObject(), REN_DontCreateRedirectors | REN_NonTransactional);
			PipelineObject->ClearInternalFlags(EInternalObjectFlags::Async);
			PipelineObject->ClearFlags(RF_Public | RF_Standalone | RF_Transactional);
			PipelineObject->MarkAsGarbage();
		}
	}

	void MakePipelinePropertiesStatesEditable(UObject* PipelineObject)
	{
		UInterchangePipelineBase* PipelineBase = nullptr;
		if (UInterchangePythonPipelineAsset* PythonPipelineAsset = Cast<UInterchangePythonPipelineAsset>(PipelineObject))
		{
			PipelineBase = Cast<UInterchangePipelineBase>(PythonPipelineAsset->GeneratedPipeline.Get());
		}
		else
		{
			PipelineBase = Cast<UInterchangePipelineBase>(PipelineObject);
		}

		// Make sure property states of pipeline object stored in preset asset are editable
		// and ReimportContext is set to false. If the preset asset is used in an import, its pipelines
		// will be duplicated and the import context will only be applied to the duplicates
		// Using base class method to avoid any logic added by the class' override.
		if (PipelineBase)
		{
			PipelineBase->UInterchangePipelineBase::AdjustSettingsForContext(FInterchangePipelineContextParams());
		}
	}

	UObject* DuplicatePipelineObject(UObject* Owner, const UObject* InPipelineObject, FSoftClassPath& PipelineClassPath, FString& CachedPipeline)
	{
		using namespace UE::Interchange;

		if (UObject* PipelineObject = FInterchangePipelineUtilities::DuplicatePipelineBaseFromObject(InPipelineObject, Owner))
		{
			// Verify pipeline can be serialized.
			if (!FPresetAssetUtilities::PipelineToString(PipelineObject, CachedPipeline) || CachedPipeline.IsEmpty())
			{
				DiscardPipelineObject(PipelineObject);
				UE_LOGF(LogInterchangeEngine, Warning, "DuplicatePipelineObject: Failed to create cache for pipeline");
				return nullptr;
			}

			PipelineClassPath = FSoftClassPath::GetOrCreateIDForClass(PipelineObject->GetClass());
			
			MakePipelinePropertiesStatesEditable(PipelineObject);

			return PipelineObject;
		}

		UE_LOGF(LogInterchangeEngine, Warning, "DuplicatePipelineObject: Failed to duplicate input pipeline object");

		return nullptr;
	}

	template<typename T>
	UClass* LoadClass(const FSoftClassPath& InClassPath)
	{
		FSoftClassPath ClassPath(InClassPath);

		// Check whether the class has been redirected or not
		FCoreRedirectObjectName RedirectedClassName = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Class, FCoreRedirectObjectName(ClassPath));
		if (RedirectedClassName.IsValid())
		{
			ClassPath = RedirectedClassName.ToString();
		}

		return ClassPath.TryLoadClass<T>();
	}

	FName FRegistryTags::TranslatorClassTag = "TranslatorClass";
	FName FRegistryTags::DisplayNameTag = "DisplayName";
	FName FRegistryTags::ImportTypeTag = "ImportType";
	FName FRegistryTags::AssetTypeTag = "AssetType";
}

void UInterchangeImportPresetAsset::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	using namespace UE::Interchange::PresetAsset;

	if (TranslatorSoftClassPath.IsValid())
	{
		Context.AddTag(FAssetRegistryTag(FRegistryTags::TranslatorClassTag, TranslatorSoftClassPath.ToString(), FAssetRegistryTag::TT_Hidden));
		Context.AddTag(FAssetRegistryTag(FRegistryTags::DisplayNameTag, DisplayName.ToString(), FAssetRegistryTag::TT_Alphabetical));
		Context.AddTag(FAssetRegistryTag(FRegistryTags::ImportTypeTag, FString::FromInt(static_cast<int32>(ImportType)), FAssetRegistryTag::TT_Hidden));
		Context.AddTag(FAssetRegistryTag(FRegistryTags::AssetTypeTag, FString::FromInt(static_cast<int32>(TranslatorAssetType)), FAssetRegistryTag::TT_Hidden));
	}

	Super::GetAssetRegistryTags(Context);
}

bool UInterchangeImportPresetAsset::IsEditable() const
{
	using namespace UE::Interchange::PresetAsset;

	if (bWasLoaded)
	{
		// Intentionally mutating this as this is for internal usage.
		// The goal is to delay the processing of the cache.
		const_cast<UInterchangeImportPresetAsset*>(this)->ProcessCaches();
		return EnumHasAllFlags(LoadedStatus, ELoadedStatus::LoadSuccessful) && CheckPipelineCacheValidity();
	}

	return TranslatorClass != nullptr && CheckPipelineCacheValidity();
}

bool UInterchangeImportPresetAsset::DeepCopy(const UInterchangeImportPresetAsset* SourcePreset)
{
	if (!SourcePreset || !SourcePreset->IsEditable())
	{
		UE_LOGF(LogInterchangeEngine, Warning, "UInterchangeImportPresetAsset : Failed because the source preset is null or not editable");
		return false;
	}

	if (TranslatorClass || TranslatorSettings || !ImportPipelineSoftClassPaths.IsEmpty() || !BuildSettings.IsEmpty())
	{
		UE_LOGF(LogInterchangeEngine, Warning, "UInterchangeImportPresetAsset : Failed because this is not a newly created asset");
		return false;
	}

	if (!SetTranslatorClass(SourcePreset->TranslatorClass))
	{
		UE_LOGF(LogInterchangeEngine, Warning, "UInterchangeImportPresetAsset : DeepCopy failed to set source's translator class");
		return false;
	}

	if (SourcePreset->TranslatorSettings && !SetTranslatorSettings(SourcePreset->TranslatorSettings))
	{
		UE_LOGF(LogInterchangeEngine, Warning, "UInterchangeImportPresetAsset : DeepCopy failed to set source's translator settings");
		return false;
	}

	DisplayName = SourcePreset->DisplayName;
	ImportType = SourcePreset->ImportType;
	TranslatorAssetType = SourcePreset->TranslatorAssetType;

	for (const TObjectPtr<UObject>& PipelineObject : SourcePreset->ImportPipelines)
	{
		if (AddPipelineObject(PipelineObject.Get()) == INDEX_NONE)
		{
			UE_LOGF(LogInterchangeEngine, Error, "UInterchangeImportPresetAsset : DeepCopy failed during the copy of pipeline objects");
			RemoveAllPipelineObjects();
			BuildSettings.Empty();
			return false;
		}
	}

	for (const TPair<FSoftClassPath, FInstancedStruct>& Entry : SourcePreset->BuildSettings)
	{
		BuildSettings.Add(Entry.Key, Entry.Value);
	}

	return true;
}

bool UInterchangeImportPresetAsset::HasTranslatorClassSet() const
{
	static const FSoftClassPath TranslatorBaseClassPath = FSoftClassPath::GetOrCreateIDForClass(UInterchangeTranslatorBase::StaticClass());

	return TranslatorSoftClassPath.IsValid() && TranslatorSoftClassPath != TranslatorBaseClassPath;
}

bool UInterchangeImportPresetAsset::SetTranslatorClass(TSubclassOf<UInterchangeTranslatorBase> InTranslatorClass)
{
	if (HasTranslatorClassSet())
	{
		UE_LOGF(LogInterchangeEngine, Warning, "Translator class is already set and cannot be changed.");
		return false;
	}

	if (InTranslatorClass)
	{
		TranslatorClass = InTranslatorClass;
		TranslatorSoftClassPath = FSoftClassPath::GetOrCreateIDForClass(TranslatorClass);

		TranslatorSettings = nullptr;
		if (!TranslatorClass->HasAnyClassFlags(CLASS_Abstract))
		{
			UInterchangeTranslatorBase* TempTranslator = NewObject<UInterchangeTranslatorBase>(GetTransientPackageAsObject(), TranslatorClass);
			
			TranslatorAssetType = TempTranslator->GetSupportedAssetTypes();

			InitializeBuildSettings();

			if (TempTranslator->GetSettings())
			{
				TranslatorSettings = DuplicateObject<UInterchangeTranslatorSettings>(TempTranslator->GetSettings(), this);
			}

			TranslatorSettingsSoftClassPath = TranslatorSettings ? FSoftClassPath::GetOrCreateIDForClass(TranslatorSettings->GetClass()) : FSoftClassPath();

			TempTranslator->MarkAsGarbage();
		}
		else
		{
			TranslatorAssetType = EInterchangeTranslatorAssetType::None;
		}

		return true;
	}

	return false;
}

bool UInterchangeImportPresetAsset::SetTranslatorSettings(const UInterchangeTranslatorSettings* InTranslatorSettings)
{
	using namespace UE::Interchange;

	IS_EDITABLE("SetTranslatorSettings")

	if (InTranslatorSettings && !TranslatorClass->HasAnyClassFlags(CLASS_Abstract))
	{
		UClass* TranslatorSettingsClass = PresetAsset::LoadClass<UInterchangeTranslatorSettings>(TranslatorSettingsSoftClassPath);
		if (TranslatorSettingsClass && TranslatorSettingsClass == InTranslatorSettings->GetClass())
		{
			TranslatorSettings = DuplicateObject<UInterchangeTranslatorSettings>(InTranslatorSettings, this);

			return true;
		}

		UE_LOGF(LogInterchangeEngine, Warning, "Cannot change the class of the translation settings of an editable preset asset.");
	}
	else if (TranslatorClass->HasAnyClassFlags(CLASS_Abstract))
	{
		UE_LOGF(LogInterchangeEngine, Warning, "Cannot set a translator settings on a preset for an abstract class.");
	}

	return false;
}

bool UInterchangeImportPresetAsset::CanAddPipelineObject(const UObject* InPipelineObject, const ANSICHAR* InCallerName)
{
	using namespace UE::Interchange;

	IS_EDITABLE("CanAddPipelineObject")

	auto LogMessage = [InCallerName](const ANSICHAR* Message)
		{
			if (InCallerName)
			{
				UE_LOGF(LogInterchangeEngine, Warning, "%s: %s", InCallerName, Message);
			}
			else
			{
				UE_LOGF(LogInterchangeEngine, Log, "CanAddPipelineObject: %s", Message);
			}
		};

	if (!InPipelineObject)
	{
		LogMessage("Cannot add pipeline because it is null");
		return false;
	}

	if (const UInterchangePipelineBase* InPipelineBase = FInterchangePipelineUtilities::GetPipelineBase(InPipelineObject))
	{
		for (TObjectPtr<UObject>& PipelineObject : ImportPipelines)
		{
			if (const UInterchangePipelineBase* PipelineBase = FInterchangePipelineUtilities::GetPipelineBase(PipelineObject.Get()))
			{
				if (PipelineBase->GetClass() == InPipelineBase->GetClass())
				{
					LogMessage("Cannot add a pipeline object of a class which is already in the array of pipeline objects.");
					return false;
				}
			}
		}

		return true;
	}

	LogMessage("Input pipeline object does not have a valid UInterchangePipelineBase object.");

	return false;
}

int32 UInterchangeImportPresetAsset::AddPipelineObject(const UObject* InPipelineObject)
{
	using namespace UE::Interchange;

	IS_EDITABLE_WITH_RETURN("AddPipelineObject", INDEX_NONE)

	// Do not proceed if a pipeline with the same class is already part of the array
	if (CanAddPipelineObject(InPipelineObject, "AddPipelineObject"))
	{
		FSoftClassPath PipelineClassPath;
		FString CachedPipeline;
		if (UObject* PipelineObject = PresetAsset::DuplicatePipelineObject(this, InPipelineObject, PipelineClassPath, CachedPipeline))
		{
			const int32 Index = ImportPipelineSoftClassPaths.Add(MoveTemp(PipelineClassPath));
			ImportPipelines.Add(PipelineObject);
			if (!bWasLoaded)
			{
				CachedPipelines.Add(TEXT(""));
			}
			else
			{
				CachedPipelines.Add(MoveTemp(CachedPipeline));
			}

			return Index;
		}

		return INDEX_NONE;
	}

	return INDEX_NONE;
}

bool UInterchangeImportPresetAsset::AddPipelineObjects(const TArray<UObject*>& InPipelineObjects)
{
	IS_EDITABLE_WITH_RETURN("AddPipelineObjects", false)

	bool bAtLeastOnePipelineAdded = false;
	for (const UObject* PipelineObject : InPipelineObjects)
	{
		bAtLeastOnePipelineAdded |= AddPipelineObject(PipelineObject) != INDEX_NONE;
	}

	return bAtLeastOnePipelineAdded;
}

bool UInterchangeImportPresetAsset::InsertPipelineObjectAt(int32 PipelineIndex, const UObject* InPipelineObject)
{
	using namespace UE::Interchange;

	IS_EDITABLE("InsertPipelineObjectAt")

	if (!ImportPipelineSoftClassPaths.IsValidIndex(PipelineIndex))
	{
		UE_LOGF(LogInterchangeEngine, Warning, "InsertPipelineObjectAt: Failed because index to insert at, %d, is invalid", PipelineIndex);
		return false;
	}

	if (!CheckPipelineCacheValidity())
	{
		UE_LOGF(LogInterchangeEngine, Error, "InsertPipelineObjectAt: Aborting insertion because Pipeline cache is out of sync.");
		return false;
	}

	if (CanAddPipelineObject(InPipelineObject, "InsertPipelineObjectAt"))
	{
		FSoftClassPath PipelineClassPath;
		FString CachedPipeline;
		if (UObject* PipelineObject = PresetAsset::DuplicatePipelineObject(this, InPipelineObject, PipelineClassPath, CachedPipeline))
		{
			ImportPipelineSoftClassPaths.Insert(MoveTemp(PipelineClassPath), PipelineIndex);
			ImportPipelines.Insert(PipelineObject, PipelineIndex);
			if (!bWasLoaded)
			{
				CachedPipelines.Insert(TEXT(""), PipelineIndex);
			}
			else
			{
				CachedPipelines.Insert(MoveTemp(CachedPipeline), PipelineIndex);
			}

			return true;
		}
	}

	return false;
}

bool UInterchangeImportPresetAsset::ReplacePipelineObjectAt(int32 PipelineIndex, const UObject* InPipelineObject)
{
	using namespace UE::Interchange;

	IS_EDITABLE("ReplacePipelineObjectAt")

	if (!ImportPipelineSoftClassPaths.IsValidIndex(PipelineIndex))
	{
		UE_LOGF(LogInterchangeEngine, Warning, "ReplacePipelineObjectAt: Failed because index is not valid");
		return false;
	}

	if (!CheckPipelineCacheValidity())
	{
		UE_LOGF(LogInterchangeEngine, Error, "ReplacePipelineObjectAt: Aborting replacement because Pipeline cache is out of sync.");
		return false;
	}

	if (!FInterchangePipelineUtilities::IsAnInterchangePipeline(InPipelineObject))
	{
		UE_LOGF(LogInterchangeEngine, Warning, "ReplacePipelineObjectAt: Failed because input pipeline object is not a valid pipeline");
		return false;
	}

	// Check whether replacement pipeline's class does not already exist
	const UInterchangePipelineBase* InPipelineBase = FInterchangePipelineUtilities::GetPipelineBase(InPipelineObject);
	if (!ensure(InPipelineBase)) // Should never happen
	{
		return false;
	}

	for (int32 Index = 0; Index < ImportPipelines.Num(); ++Index)
	{
		if (Index != PipelineIndex)
		{
			if (const UInterchangePipelineBase* PipelineBase = FInterchangePipelineUtilities::GetPipelineBase(ImportPipelines[Index].Get()))
			{
				if (PipelineBase->GetClass() == InPipelineBase->GetClass())
				{
					UE_LOGF(LogInterchangeEngine, Warning, "ReplacePipelineObjectAt: Failed because input pipeline object's class already in preset's pipelines");
					return false;
				}
			}
		}
	}

	FSoftClassPath PipelineClassPath;
	FString CachedPipeline;
	if (UObject* PipelineObject = PresetAsset::DuplicatePipelineObject(this, InPipelineObject, PipelineClassPath, CachedPipeline))
	{
		UObject* OldPipelineObject = ImportPipelines[PipelineIndex];
		ImportPipelineSoftClassPaths[PipelineIndex] = MoveTemp(PipelineClassPath);
		ImportPipelines[PipelineIndex] = PipelineObject;
		if (!bWasLoaded)
		{
			CachedPipelines[PipelineIndex].Empty();
		}
		else
		{
			CachedPipelines[PipelineIndex] = MoveTemp(CachedPipeline);
		}

		PresetAsset::DiscardPipelineObject(OldPipelineObject);

		return true;
	}

	return false;
}

bool UInterchangeImportPresetAsset::RemovePipelineObject(int32 PipelineIndex)
{
	using namespace UE::Interchange;

	IS_EDITABLE("RemovePipelineObject")

	if (ImportPipelineSoftClassPaths.IsValidIndex(PipelineIndex))
	{
		TObjectPtr<UObject> PipelineToRemove = ImportPipelines[PipelineIndex];

		ImportPipelineSoftClassPaths.RemoveAt(PipelineIndex);
		ImportPipelines.RemoveAt(PipelineIndex);
		CachedPipelines.RemoveAt(PipelineIndex);

		PresetAsset::DiscardPipelineObject(PipelineToRemove);

		return true;
	}

	UE_LOGF(LogInterchangeEngine, Warning, "RemovePipelineObject: Failed because index is not valid");

	return false;
}

bool UInterchangeImportPresetAsset::RemoveAllPipelineObjects()
{
	using namespace UE::Interchange;

	IS_EDITABLE("RemoveAllPipelineObjects")

	for (TObjectPtr<UObject>& PipelineToRemove : ImportPipelines)
	{
		PresetAsset::DiscardPipelineObject(PipelineToRemove.Get());
	}

	ImportPipelineSoftClassPaths.Empty();
	ImportPipelines.Empty();
	CachedPipelines.Empty();

	return true;
}

void UInterchangeImportPresetAsset::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	Ar.UsingCustomVersion(FInterchangeCustomVersion::GUID);
	int32 CustomVersion = Ar.CustomVer(FInterchangeCustomVersion::GUID);
	if (Ar.IsLoading())
	{
		CachedCustomVersions = Ar.GetCustomVersions();
	}

	if (CustomVersion >= FInterchangeCustomVersion::SerializedInterchangeObjectStoring)
	{
		Ar << CachedTranslatorSettings;
		Ar << CachedPipelines;
	}
}

void UInterchangeImportPresetAsset::PostLoad()
{
	using namespace UE::Interchange::PresetAsset;

	Super::PostLoad();

	if (HasAnyFlags(RF_ClassDefaultObject | RF_ArchetypeObject))
	{
		return;
	}

	ResolveSoftClassPathsFromStrings();

	ConvertLegacyBuildSettings();

	InitializeBuildSettings();

	bWasLoaded = true;
	LoadedStatus = ELoadedStatus::NotLoaded;
}

void UInterchangeImportPresetAsset::ResolveSoftClassPathsFromStrings()
{
	// Assets saved before the FString properties existed only have the deprecated FSoftClassPath ones.
	// The migrated values are written back as strings on the next save. Deprecated properties are never saved, so they need no clearing.
	if (TranslatorClassPathString.IsEmpty() && TranslatorClassPath_DEPRECATED.IsValid())
	{
		TranslatorClassPathString = TranslatorClassPath_DEPRECATED.ToString();
	}

	if (TranslatorSettingsClassPathString.IsEmpty() && TranslatorSettingsClassPath_DEPRECATED.IsValid())
	{
		TranslatorSettingsClassPathString = TranslatorSettingsClassPath_DEPRECATED.ToString();
	}

	if (ImportPipelineClassPathStrings.IsEmpty() && !ImportPipelineClassPaths_DEPRECATED.IsEmpty())
	{
		ImportPipelineClassPathStrings.Reserve(ImportPipelineClassPaths_DEPRECATED.Num());
		for (const FSoftClassPath& DeprecatedClassPath : ImportPipelineClassPaths_DEPRECATED)
		{
			ImportPipelineClassPathStrings.Add(DeprecatedClassPath.ToString());
		}
	}

	TranslatorSoftClassPath = FSoftClassPath(TranslatorClassPathString);
	TranslatorSettingsSoftClassPath = FSoftClassPath(TranslatorSettingsClassPathString);

	ImportPipelineSoftClassPaths.Reset(ImportPipelineClassPathStrings.Num());
	for (const FString& PipelineClassPathString : ImportPipelineClassPathStrings)
	{
		ImportPipelineSoftClassPaths.Add(FSoftClassPath(PipelineClassPathString));
	}
}

void UInterchangeImportPresetAsset::StoreSoftClassPathsAsStrings()
{
	TranslatorClassPathString = TranslatorSoftClassPath.ToString();
	TranslatorSettingsClassPathString = TranslatorSettingsSoftClassPath.ToString();

	ImportPipelineClassPathStrings.Reset(ImportPipelineSoftClassPaths.Num());
	for (const FSoftClassPath& PipelineClassPath : ImportPipelineSoftClassPaths)
	{
		ImportPipelineClassPathStrings.Add(PipelineClassPath.ToString());
	}
}

void UInterchangeImportPresetAsset::ProcessCaches()
{
	using namespace UE::Interchange;

	if (!bWasLoaded || EnumHasAnyFlags(LoadedStatus, PresetAsset::ELoadedStatus::CachesProcessed))
	{
		return;
	}

	LoadedStatus = PresetAsset::ELoadedStatus::CachesProcessed;

	TranslatorClass = PresetAsset::LoadClass<UInterchangeTranslatorBase>(TranslatorSoftClassPath);
	if (!TranslatorClass)
	{
		return;
	}
	LoadedStatus |= PresetAsset::ELoadedStatus::TranslatorClassValid;

	TranslatorSettings = nullptr;
	if (TranslatorSettingsSoftClassPath.IsValid())
	{
		if (UClass* TranslatorSettingsClass = PresetAsset::LoadClass<UInterchangeTranslatorSettings>(TranslatorSettingsSoftClassPath))
		{
			LoadedStatus |= PresetAsset::ELoadedStatus::TranslatorSettingsClassValid;
			TranslatorSettings = NewObject<UInterchangeTranslatorSettings>(this, TranslatorSettingsClass);
			LoadTranslatorSettingsFromCache();
		}
		else
		{
			TranslatorSettingsSoftClassPath = FSoftClassPath();

			UInterchangeTranslatorBase* TempTranslator = NewObject<UInterchangeTranslatorBase>(GetTransientPackageAsObject(), TranslatorClass);

			if (UInterchangeTranslatorSettings* TempTranslatorSettings = TempTranslator->GetSettings())
			{
				TranslatorSettings = DuplicateObject<UInterchangeTranslatorSettings>(TempTranslatorSettings, this);
				TranslatorSettingsSoftClassPath = FSoftClassPath::GetOrCreateIDForClass(TranslatorSettings->GetClass());
			}
			else
			{
				TranslatorSettingsSoftClassPath = FSoftClassPath();
			}

			LoadedStatus |= PresetAsset::ELoadedStatus::TranslatorSettingsClassValid;
			CachedTranslatorSettings = TEXT("");

			TempTranslator->MarkAsGarbage();
		}

		if (TranslatorSettings)
		{
			LoadedStatus |= PresetAsset::ELoadedStatus::TranslatorSettingsCacheValid;
		}
	}
	else // No TranslatorSettings class is a valid case
	{
		LoadedStatus |= PresetAsset::ELoadedStatus::TranslatorSettingsClassValid;
		LoadedStatus |= PresetAsset::ELoadedStatus::TranslatorSettingsCacheValid;
	}

	LoadPipelinesFromCache();
}

void UInterchangeImportPresetAsset::InitializeBuildSettings()
{
	// TranslatorAssetType is only set by SetTranslatorClass, which does not run on load, so a loaded asset
	// can still have it as None. Derive it from the (reliably serialized) TranslatorClassPathString, resolved to TranslatorSoftClassPath, in that case.
	if (TranslatorAssetType == EInterchangeTranslatorAssetType::None && TranslatorSoftClassPath.IsValid())
	{
		if (UClass* ResolvedTranslatorClass = UE::Interchange::PresetAsset::LoadClass<UInterchangeTranslatorBase>(TranslatorSoftClassPath))
		{
			if (!ResolvedTranslatorClass->HasAnyClassFlags(CLASS_Abstract))
			{
				UInterchangeTranslatorBase* TempTranslator = NewObject<UInterchangeTranslatorBase>(GetTransientPackageAsObject(), ResolvedTranslatorClass);
				TranslatorAssetType = TempTranslator->GetSupportedAssetTypes();
				TempTranslator->MarkAsGarbage();
			}
		}
	}

	if (EnumHasAnyFlags(TranslatorAssetType, EInterchangeTranslatorAssetType::Meshes) && !bWasLoaded)
	{
#if WITH_EDITOR
		BuildSettings.FindOrAdd(UStaticMesh::StaticClass(), FInstancedStruct::Make(FInterchangeStaticMeshBuildSettings{}));
#endif
		BuildSettings.FindOrAdd(USkeletalMesh::StaticClass(), FInstancedStruct::Make(FInterchangeSkeletalMeshBuildSettings{}));
	}
}

void UInterchangeImportPresetAsset::ConvertLegacyBuildSettings()
{
	for (TPair<FSoftClassPath, FInstancedStruct>& Entry : BuildSettings)
	{
		FInstancedStruct& Value = Entry.Value;
		const UScriptStruct* InnerType = Value.GetScriptStruct();
		if (!InnerType)
		{
			continue;
		}

		// Older presets stored the raw engine build-settings struct directly in the FInstancedStruct.
		// Wrap it into the new type so its data lives under the wrapper's BuildSettings member while
		// NaniteSettings keeps its default value. The type checks make this a no-op for new-format entries.
#if WITH_EDITOR
		if (InnerType == FMeshBuildSettings::StaticStruct())
		{
			FInterchangeStaticMeshBuildSettings Wrapper;
			Wrapper.BuildSettings = Value.Get<FMeshBuildSettings>();
			Value.InitializeAs<FInterchangeStaticMeshBuildSettings>(Wrapper);
			continue;
		}
#endif
		if (InnerType == FSkeletalMeshBuildSettings::StaticStruct())
		{
			FInterchangeSkeletalMeshBuildSettings Wrapper;
			Wrapper.BuildSettings = Value.Get<FSkeletalMeshBuildSettings>();
			Value.InitializeAs<FInterchangeSkeletalMeshBuildSettings>(Wrapper);
		}
	}
}

void UInterchangeImportPresetAsset::PreSave(FObjectPreSaveContext SaveContext)
{
	Super::PreSave(SaveContext);

	if (HasAnyFlags(RF_ClassDefaultObject | RF_ArchetypeObject))
	{
		return;
	}

	StoreSoftClassPathsAsStrings();
	CacheTranslatorSettings();
	CachePipelineObjects();
}

#if WITH_EDITOR
void UInterchangeImportPresetAsset::PreEditChange(FProperty* PropertyAboutToChange)
{
	Super::PreEditChange(PropertyAboutToChange);

	ImportPipelinesBeforeEdit.Reset();
	if (PropertyAboutToChange && PropertyAboutToChange->GetFName() == GET_MEMBER_NAME_CHECKED(UInterchangeImportPresetAsset, ImportPipelines))
	{
		ImportPipelinesBeforeEdit.Reserve(ImportPipelines.Num());
		for (const TObjectPtr<UObject>& PipelineObject : ImportPipelines)
		{
			ImportPipelinesBeforeEdit.Add(PipelineObject.Get());
		}
	}
}

void UInterchangeImportPresetAsset::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (PropertyChangedEvent.ChangeType == EPropertyChangeType::ArrayMove
		&& PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(UInterchangeImportPresetAsset, ImportPipelines))
	{
		ReorderCachesToMatchImportPipelines();
	}

	ImportPipelinesBeforeEdit.Reset();
}

void UInterchangeImportPresetAsset::ReorderCachesToMatchImportPipelines()
{
	if (!CheckPipelineCacheValidity() || ImportPipelinesBeforeEdit.Num() != ImportPipelines.Num())
	{
		UE_LOGF(LogInterchangeEngine, Warning, "Cannot reorder pipeline caches: mismatching number of pipeline classes, cached strings and pipeline objects");
		return;
	}

	const int32 PipelineCount = ImportPipelines.Num();
	TArray<FSoftClassPath> ReorderedClassPaths;
	TArray<FString> ReorderedCachedPipelines;
	ReorderedClassPaths.Reserve(PipelineCount);
	ReorderedCachedPipelines.Reserve(PipelineCount);

	for (const TObjectPtr<UObject>& PipelineObject : ImportPipelines)
	{
		const int32 PreviousIndex = PipelineObject ? ImportPipelinesBeforeEdit.IndexOfByKey(PipelineObject.Get()) : INDEX_NONE;

		if (PreviousIndex == INDEX_NONE)
		{
			UE_LOGF(LogInterchangeEngine, Warning, "Cannot reorder pipeline caches: a pipeline object is null or was not part of the array before the move");
			return;
		}

		ReorderedClassPaths.Add(ImportPipelineSoftClassPaths[PreviousIndex]);
		ReorderedCachedPipelines.Add(CachedPipelines[PreviousIndex]);
	}

	ImportPipelineSoftClassPaths = MoveTemp(ReorderedClassPaths);
	CachedPipelines = MoveTemp(ReorderedCachedPipelines);
	StoreSoftClassPathsAsStrings();
}
#endif

void UInterchangeImportPresetAsset::LoadTranslatorSettingsFromCache()
{
	using namespace UE::Interchange;
	using namespace UE::Interchange::PresetAsset;

	if (TranslatorSettings)
	{
		if (FPresetAssetUtilities::TranslatorSettingsFromString(CachedTranslatorSettings, *TranslatorSettings))
		{
			LoadedStatus |= ELoadedStatus::TranslatorSettingsCacheValid;
			
			// Empty CachedTranslatorSettings as it will be filled back up on the next save
			CachedTranslatorSettings = TEXT("");
		}
	}
}

void UInterchangeImportPresetAsset::CacheTranslatorSettings()
{
	using namespace UE::Interchange;
	using namespace UE::Interchange::PresetAsset;

	// Keep existing cache if cache was not loaded
	if (EnumHasAllFlags(LoadedStatus, ELoadedStatus::TranslatorSettingsClassValid | ELoadedStatus::TranslatorSettingsCacheValid))
	{
		CachedTranslatorSettings = {};

		if (TranslatorSettings)
		{
			if (!FPresetAssetUtilities::TranslatorSettingsToString(*TranslatorSettings, CachedTranslatorSettings))
			{
				CachedTranslatorSettings = {};
			}
		}
	}
}

void UInterchangeImportPresetAsset::CachePipelineObjects()
{
	using namespace UE::Interchange;

	const int32 PipelineCount = ImportPipelineSoftClassPaths.Num();

	// Return if count of pipeline object's classes differ from count of cached Json string
	if (!ensure(CachedPipelines.Num() == PipelineCount))
	{
		UE_LOGF(LogInterchangeEngine, Error, "Mismatching number of pipeline object classes and cached Json strings");
		return;
	}

	// This asset was loaded but cached pipelines were not processed. No need to cache
	if (bWasLoaded && !EnumHasAnyFlags(LoadedStatus, PresetAsset::ELoadedStatus::CachesProcessed))
	{
		return;
	}

	// Abort if count of pipeline object's classes differ from count of in memory pipeline objects
	if (!ensure(PipelineCount == ImportPipelines.Num()))
	{
		UE_LOGF(LogInterchangeEngine, Error, "Mismatching number of pipeline object classes, in memory pipeline objects");
		return;
	}

	for (int32 Index = 0; Index < PipelineCount; ++Index)
	{
		if (!PresetAsset::LoadClass<UObject>(ImportPipelineSoftClassPaths[Index]))
		{
			continue;
		}

		CachedPipelines[Index].Empty();
		if (!FPresetAssetUtilities::PipelineToString(ImportPipelines[Index], CachedPipelines[Index]))
		{
			UE_LOGF(LogInterchangeEngine, Error, "Failed to cache pipeline object %ls", *FInterchangePipelineUtilities::GetPipelineDisplayName(ImportPipelines[Index]));
		}
	}
}

void UInterchangeImportPresetAsset::LoadPipelinesFromCache()
{
	using namespace UE::Interchange;
	using namespace UE::Interchange::PresetAsset;

	const int32 PipelineCount = CachedPipelines.Num();
	if (ImportPipelineSoftClassPaths.Num() != PipelineCount)
	{
		UE_LOGF(LogInterchangeEngine, Warning, "Mismatching number of pipeline object classes and objects");
		return;
	}

	bool bAllPipelineClassesValid = true;
	bool bAllPipelineCachesValid = true;
	ImportPipelines.SetNum(PipelineCount);

	for (int32 Index = 0; Index < PipelineCount; ++Index)
	{
		// Check whether the class has been redirected or not
		FCoreRedirectObjectName RedirectedClassName = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Class, FCoreRedirectObjectName(ImportPipelineSoftClassPaths[Index]));
		if (RedirectedClassName.IsValid())
		{
			ImportPipelineSoftClassPaths[Index] = RedirectedClassName.ToString();
		}

		UClass* PipelineClass = FInterchangePipelineUtilities::GetPipelineClassFromPath(ImportPipelineSoftClassPaths[Index]);
		if (!PipelineClass)
		{
			bAllPipelineClassesValid = false;
			// Skip this entry as the pipeline's class is not part of the current project
			// It is assumed that the pipeline cache is valid
			UE_LOGF(LogInterchangeEngine, Warning, "%ls class cannot be loaded", *ImportPipelineSoftClassPaths[Index].GetAssetPathString());
			continue;
		}

		if (CachedPipelines[Index].IsEmpty())
		{
			// Something is wrong. The pipeline's class of this entry exists but its cache is empty
			// Try to recover by using a duplicate of the default object of the pipeline's class
			FObjectDuplicationParameters DupParams = InitStaticDuplicateObjectParams(PipelineClass->GetDefaultObject(), this);
			ImportPipelines[Index] = StaticDuplicateObjectEx(DupParams);
			
			UE_LOGF(LogInterchangeEngine, Warning, "Cache for %ls class was empty. Duplicated the class's CDO.", *ImportPipelineSoftClassPaths[Index].GetAssetPathString());
		}
		else
		{
			ImportPipelines[Index] = FPresetAssetUtilities::PipelineFromString(CachedPipelines[Index], PipelineClass, this);
		}

		bAllPipelineCachesValid &= ImportPipelines[Index] != nullptr;
	}

	if (bAllPipelineClassesValid)
	{
		LoadedStatus |= ELoadedStatus::PipelineObjectClassesValid;
	}

	if (bAllPipelineCachesValid)
	{
		LoadedStatus |= ELoadedStatus::PipelineObjectCachesValid;
	}
}

bool UInterchangeImportPresetAsset::GetBuildSettings(UClass* ObjectClass, FInstancedStruct& OutBuildSettings) const
{
	if (ObjectClass)
	{
		if (const FInstancedStruct* BuildSettingsStruct = BuildSettings.Find(FSoftClassPath::GetOrCreateIDForClass(ObjectClass)))
		{
			OutBuildSettings = *BuildSettingsStruct;
			return true;
		}
	}

	return false;
}

bool UInterchangeImportPresetAsset::SetBuildSettings(UClass* ObjectClass, const FInstancedStruct& InBuildSettings)
{
	IS_EDITABLE("SetBuildSettings")

	if (ObjectClass)
	{
		FInstancedStruct& BuildSettingsStruct = BuildSettings.FindOrAdd(FSoftClassPath::GetOrCreateIDForClass(ObjectClass));
		BuildSettingsStruct = InBuildSettings;

		return true;
	}

	return false;
}

void UInterchangeImportPresetAsset::GetClassesWithBuildSettings(TArray<UClass*>& Classes) const
{
	TSet<FSoftClassPath> ClassSoftPaths;
	BuildSettings.GetKeys(ClassSoftPaths);

	Classes.Empty(ClassSoftPaths.Num());
	for (const FSoftClassPath& SoftPath : ClassSoftPaths)
	{
		if (UClass* Class = SoftPath.TryLoadClass<UObject>())
		{
			Classes.Add(Class);
		}
	}
}

