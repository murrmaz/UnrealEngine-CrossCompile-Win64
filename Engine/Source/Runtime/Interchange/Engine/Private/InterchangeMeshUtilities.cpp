// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "InterchangeMeshUtilities.h"

#include "AssetCompilingManager.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Async/Future.h"
#include "Editor/IEditorMiscProvider.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "Engine/StaticMesh.h"
#include "Framework/Notifications/NotificationManager.h"
#include "InterchangeAssetImportData.h"
#include "InterchangeFactoryBase.h"
#include "InterchangeFilePickerBase.h"
#include "InterchangeEngineLogPrivate.h"
#include "InterchangeManager.h"
#include "InterchangeImportPresetAsset.h"
#include "InterchangeImportPresetUtilities.h"
#include "InterchangePresetProjectSettings.h"
#include "InterchangePythonPipelineBase.h"
#include "InterchangeSourceData.h"
#include "Logging/LogMacros.h"
#include "MeshDescription.h"
#include "Misc/ScopedSlowTask.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedMeshComponentScopes.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshEngineData.h"
#include "StructUtils/InstancedStruct.h"
#include "UObject/Class.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"
#include "Widgets/Notifications/SNotificationList.h"

#if WITH_EDITOR
#include "Engine/StaticMeshSourceData.h"
#include "LODUtilities.h"
#include "StaticMeshEditorData.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(InterchangeMeshUtilities)

namespace UE::Interchange::Private
{
	void DeletePathAssets(const FString& ImportAssetPath)
	{
		FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");

		TArray<FAssetData> AssetsToDelete;
		AssetRegistryModule.Get().GetAssetsByPath(FName(*ImportAssetPath), AssetsToDelete, true);
		for (FAssetData AssetData : AssetsToDelete)
		{
			UObject* ObjToDelete = AssetData.GetAsset();
			if (ObjToDelete)
			{
				//Avoid temporary package to be saved
				UPackage* Package = ObjToDelete->GetOutermost();
				Package->SetDirtyFlag(false);
				//Avoid gc, remove keep flags
				ObjToDelete->ClearFlags(RF_Standalone);
				ObjToDelete->ClearInternalFlags(EInternalObjectFlags::Async);
				//Make the object transient to prevent saving
				ObjToDelete->SetFlags(RF_Transient);
			}
		}
	}

	/**
	 * Return the preset set on the AsyncHelper associated with the current import, if any.
	 * On reimport, it only applies to the asset associated with the current import
	 * which is the asset the build settings were taken from.
	 */
	const UInterchangeImportPresetAsset* GetPresetFromImportParams(const UInterchangeFactoryBase::FImportAssetObjectParams& Params)
	{
		if (Params.AsyncHelperUid == INDEX_NONE)
		{
			return nullptr;
		}

		TSharedPtr<UE::Interchange::FImportAsyncHelper, ESPMode::ThreadSafe> AsyncHelper = UInterchangeManager::GetInterchangeManager().GetAsyncHelper(Params.AsyncHelperUid);
		if (!AsyncHelper.IsValid())
		{
			return nullptr;
		}

		if (Params.ReimportObject && AsyncHelper->TaskData.ReimportObject != Params.ReimportObject)
		{
			return nullptr;
		}

		return AsyncHelper->ImportPreset.Get();
	}

	/**
	 * Retrieves the build settings of the given mesh class from the given FImportAssetObjectParams
	 * @return false if no build settings was applied.
	 */
	template<typename BuildSettingsWrapperType, typename BuildSettingsType>
	bool ResolveMeshBuildSettings(UClass* MeshClass, const UInterchangeFactoryBase::FImportAssetObjectParams& Params, BuildSettingsType& OutBuildSettings, FMeshNaniteSettings& OutNaniteSettings)
	{
		// Check whether a preset was attached to the ASyncHelper in this import
		if (const UInterchangeImportPresetAsset* ImportPreset = GetPresetFromImportParams(Params))
		{
			FInstancedStruct Settings;
			if (!ImportPreset->GetBuildSettings(MeshClass, Settings))
			{
				return false;
			}

			const BuildSettingsWrapperType* MeshSettings = Settings.GetPtr<BuildSettingsWrapperType>();
			if (!MeshSettings)
			{
				return false;
			}

			OutBuildSettings = MeshSettings->BuildSettings;
			OutNaniteSettings = MeshSettings->NaniteSettings;

			return true;
		}

		return false;
	}
}

FInterchangeSkeletalMeshAlternateSkinWeightPostImportTask::FInterchangeSkeletalMeshAlternateSkinWeightPostImportTask(USkeletalMesh* InSkeletalMesh)
	:SkeletalMesh(InSkeletalMesh)
{

}

void FInterchangeSkeletalMeshAlternateSkinWeightPostImportTask::Execute()
{
#if WITH_EDITOR
	//This code works only on the game thread and is not asynchronous
	if (!ensure(IsInGameThread()))
	{
		return;
	}

	//The delegate must be bound if we want to reimport the alternate skinning.
	if (!SkeletalMesh
		|| !ReimportAlternateSkinWeightDelegate.IsBound()
		|| ReImportAlternateSkinWeightsLods.IsEmpty())
	{
		return;
	}

	//User say yes so re-import the alternate skinning
	const int32 LodCount = SkeletalMesh->GetLODNum();
	float ProgressCount = LodCount + 0.1f;

	FScopedSlowTask Progress(ProgressCount, NSLOCTEXT("UInterchangeSkeletalMeshPostImportTask", "SkeletalMeshPostImportTaskGameThread", "Executing Skeletal Mesh Post Import Tasks..."));
	Progress.MakeDialog();
	{
		//Make sure we rebuild the skeletal mesh after re-importing all skin weight
		FScopedSkeletalMeshPostEditChange ScopePostEditChange(SkeletalMesh);

		//Wait until the asset is finish building then lock the skeletal mesh properties to prevent the UI to update during the alternate skinning reimport
		FEvent* LockEvent = SkeletalMesh->LockPropertiesUntil();
		FSkinnedAssetAsyncBuildScope AsyncBuildScope(SkeletalMesh);

		//We have a 0.1 progress for the lock
		Progress.EnterProgressFrame(0.1f);

		//Reimport all the alternate skinning
		for (int32 LodIndex = 0; LodIndex < LodCount; ++LodIndex)
		{
			if (ReImportAlternateSkinWeightsLods.Contains(LodIndex))
			{
				// This delegate should execute the following editor function
				// FSkinWeightsUtilities::ReimportAlternateSkinWeight(SkeletalMesh, LodIndex);
				ReimportAlternateSkinWeightDelegate.Execute(SkeletalMesh, LodIndex);
			}
			Progress.EnterProgressFrame(1.0f);
		}

		//Release the skeletal mesh async properties
		LockEvent->Trigger();

		//Skeletal mesh will rebuild when going out of scope
	}
#endif //WITH_EDITOR
}

//DECLARE_DELEGATE_RetVal_TwoParams(bool, FInterchangeReimportAlternateSkinWeight, USkeletalMesh*, int32 LodIndex);

bool FInterchangeSkeletalMeshAlternateSkinWeightPostImportTask::AddLodToReimportAlternate(int32 LodToAdd)
{
	if (!SkeletalMesh || !SkeletalMesh->IsValidLODIndex(LodToAdd))
	{
		return false;
	}
	ReImportAlternateSkinWeightsLods.AddUnique(LodToAdd);
	return true;
}

bool UInterchangeMeshUtilities::ShowMeshFilePicker(FString& OutFilename, const FText& Title)
{
#if WITH_EDITOR
	IEditorMiscProvider* EditorMiscProvider = GetEditorMiscProvider();
	if (EditorMiscProvider && !EditorMiscProvider->PromptForImportDuringPlayInEditor(/*bIsAutomated*/ false))
	{
		return false;
	}
#endif

	//Pop a file picker that join both interchange and other format
	//Ask the user for a file path
	UInterchangeFilePickerBase* FilePicker = nullptr;

	//In runtime we do not have any pipeline configurator
#if WITH_EDITORONLY_DATA
	TSoftClassPtr <UInterchangeFilePickerBase> FilePickerClass = UE::Interchange::FPresetAssetUtilities::GetFilePickerClass();
	if (FilePickerClass.IsLoaded())
	{
		UClass* FilePickerClassLoaded = FilePickerClass.LoadSynchronous();
		if (FilePickerClassLoaded)
		{
			FilePicker = NewObject<UInterchangeFilePickerBase>(GetTransientPackage(), FilePickerClassLoaded, NAME_None, RF_NoFlags);
		}
	}
#endif
	if (FilePicker)
	{
		FInterchangeFilePickerParameters Parameters;
		Parameters.bAllowMultipleFiles = false;
		Parameters.Title = Title;
		Parameters.bShowAllFactoriesExtension = false;
		TArray<FString> Filenames;
		bool bFilePickerResult = FilePicker->ScriptedFilePickerForTranslatorAssetType(EInterchangeTranslatorAssetType::Meshes, Parameters, Filenames);
		if (bFilePickerResult && Filenames.Num() > 0)
		{
			OutFilename = Filenames[0];
			return FPaths::FileExists(OutFilename);
		}
	}
	return false;
}

TFuture<bool> UInterchangeMeshUtilities::ImportCustomLod(UObject* MeshObject, const int32 LodIndex, const UInterchangeSourceData* SourceData, bool bAsync)
{
	TSharedPtr<TPromise<bool>> Promise = MakeShared<TPromise<bool>>();
	
	return InternalImportCustomLod(Promise, MeshObject, LodIndex, SourceData, bAsync);
}

void UInterchangeMeshUtilities::ApplyStaticMeshBuildSettings(UStaticMesh& StaticMesh, const UInterchangeFactoryBase::FImportAssetObjectParams& Params)
{
#if WITH_EDITOR
	if (!UE::Interchange::FPresetAssetUtilities::IsImportPresetEnable())
	{
		return;
	}

	FMeshBuildSettings PresetBuildSettings;
	FMeshNaniteSettings NaniteSettings;
	const bool bResolvedSettings = UE::Interchange::Private::ResolveMeshBuildSettings<FInterchangeStaticMeshBuildSettings, FMeshBuildSettings>(UStaticMesh::StaticClass(), Params, PresetBuildSettings, NaniteSettings);

	if (!bResolvedSettings)
	{
		return;
	}

	FStaticMeshEditorData& EditorData = StaticMesh.GetPartial<FStaticMeshEditorData>();
	for (int32 LodIndex = 0; LodIndex < EditorData.GetNumSourceModels(); ++LodIndex)
	{
		if (EditorData.IsSourceModelValid(LodIndex))
		{
			FStaticMeshSourceModel& SrcModel = EditorData.GetSourceModel(LodIndex);
			const int32 PreservedDstLightmapIndex = SrcModel.BuildSettings.DstLightmapIndex;
			SrcModel.BuildSettings = PresetBuildSettings;
			SrcModel.BuildSettings.DstLightmapIndex = PreservedDstLightmapIndex;
		}
	}

	StaticMesh.SetNaniteSettings(NaniteSettings);
#endif
}

void UInterchangeMeshUtilities::ApplySkeletalMeshBuildSettings(USkeletalMesh& SkeletalMesh, const UInterchangeFactoryBase::FImportAssetObjectParams& Params)
{
	if (!UE::Interchange::FPresetAssetUtilities::IsImportPresetEnable())
	{
		return;
	}

	FSkeletalMeshBuildSettings PresetBuildSettings;
	FMeshNaniteSettings NaniteSettings;
	const bool bResolvedSettings = UE::Interchange::Private::ResolveMeshBuildSettings<FInterchangeSkeletalMeshBuildSettings, FSkeletalMeshBuildSettings>(USkeletalMesh::StaticClass(), Params, PresetBuildSettings, NaniteSettings);

	if (!bResolvedSettings)
	{
		return;
	}

	for (int32 LodIndex = 0; LodIndex < SkeletalMesh.GetLODNum(); ++LodIndex)
	{
		if (FSkeletalMeshLODInfo* SkeletalMeshLODInfo = SkeletalMesh.GetLODInfo(LodIndex))
		{
			SkeletalMeshLODInfo->BuildSettings = PresetBuildSettings;
		}
	}

#if WITH_EDITORONLY_DATA
	SkeletalMesh.SetNaniteSettings(NaniteSettings);
#endif // WITH_EDITORONLY_DATA
}

TFuture<bool> UInterchangeMeshUtilities::InternalImportCustomLod(TSharedPtr<TPromise<bool>> Promise, UObject* MeshObject, const int32 LodIndex, const UInterchangeSourceData* SourceData, bool bAsync)
{
#if WITH_EDITOR
	UInterchangeManager& InterchangeManager = UInterchangeManager::GetInterchangeManager();

	UInterchangeAssetImportData* InterchangeAssetImportData = nullptr;
	USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(MeshObject);
	UStaticMesh* StaticMesh = Cast<UStaticMesh>(MeshObject);
	EInterchangePipelineContext ImportType = EInterchangePipelineContext::AssetCustomLODImport;
	bool bInvalidLodIndex = false;
	UObject* SourceImportData = nullptr;
	UClass* ObjectType = nullptr;
	if (SkeletalMesh)
	{
		SourceImportData = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetAssetImportData();
		InterchangeAssetImportData = Cast<UInterchangeAssetImportData>(SourceImportData);
		if (SkeletalMesh->GetLODNum() > LodIndex)
		{
			ImportType = EInterchangePipelineContext::AssetCustomLODReimport;
		}
		if (LodIndex > SkeletalMesh->GetLODNum())
		{
			bInvalidLodIndex = true;
		}
		ObjectType = USkeletalMesh::StaticClass();
	}
	else if (StaticMesh)
	{
		SourceImportData = StaticMesh->GetPartial<FStaticMeshEngineData>().GetAssetImportData();
		InterchangeAssetImportData = Cast<UInterchangeAssetImportData>(SourceImportData);
		if (StaticMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels() > LodIndex)
		{
			ImportType = EInterchangePipelineContext::AssetCustomLODReimport;
		}
		if (LodIndex > StaticMesh->GetPartial<FStaticMeshEditorData>().GetNumSourceModels())
		{
			bInvalidLodIndex = true;
		}
		ObjectType = UStaticMesh::StaticClass();
	}
	else
	{
		//We support Import custom LOD only for skeletalmesh and staticmesh
		Promise->SetValue(false);
		return Promise->GetFuture();
	}

	if (bInvalidLodIndex)
	{
		UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::InternalImportCustomLod: Invalid mesh LOD index %d, no prior LOD index exists.", LodIndex);
		Promise->SetValue(false);
		return Promise->GetFuture();
	}

	const bool bInterchangeCanImportSourceData = InterchangeManager.CanTranslateSourceData(SourceData);

	if (!bInterchangeCanImportSourceData)
	{
		UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::InternalImportCustomLod: Cannot import mesh LOD index %d, no interchange translator support this source file. [%ls]", LodIndex, *(SourceData->GetFilename()));
		Promise->SetValue(false);
		return Promise->GetFuture();
	}

	//Convert the asset import data if needed
	if (!InterchangeAssetImportData)
	{
		//Try to convert the asset import data
		InterchangeManager.ConvertImportData(SourceImportData, UInterchangeAssetImportData::StaticClass(), reinterpret_cast<UObject**>(&InterchangeAssetImportData));
	}

	FImportAssetParameters ImportAssetParameters;
	ImportAssetParameters.bIsAutomated = true;
	FInterchangePipelineContextParams ContextParams;
	ContextParams.ContextType = ImportType;
	ContextParams.ImportObjectType = ObjectType;
	if (InterchangeAssetImportData)
	{
		TArray<UObject*> Pipelines = InterchangeAssetImportData->GetPipelines();
		for (UObject* SelectedPipeline : Pipelines)
		{
			UInterchangePipelineBase* GeneratedPipeline = nullptr;
			if (UInterchangePythonPipelineAsset* PythonPipelineAsset = Cast<UInterchangePythonPipelineAsset>(SelectedPipeline))
			{
				GeneratedPipeline = Cast<UInterchangePipelineBase>(StaticDuplicateObject(PythonPipelineAsset->GeneratedPipeline, GetTransientPackage()));
			}
			else
			{
				GeneratedPipeline = Cast<UInterchangePipelineBase>(StaticDuplicateObject(SelectedPipeline, GetTransientPackage()));
			}
			if (ensure(GeneratedPipeline))
			{
				GeneratedPipeline->AdjustSettingsForContext(ContextParams);
				ImportAssetParameters.OverridePipelines.Add(GeneratedPipeline);
			}
		}
	}
	else
	{
		//Create import data
		InterchangeAssetImportData = NewObject<UInterchangeAssetImportData>();

		if (const UClass* GenericPipelineClass = UE::Interchange::FPresetAssetUtilities::GetGenericPipelineClass().LoadSynchronous())
		{
			if (UInterchangePipelineBase* GenericPipeline = NewObject<UInterchangePipelineBase>(GetTransientPackage(), GenericPipelineClass))
			{
				GenericPipeline->ClearFlags(EObjectFlags::RF_Standalone | EObjectFlags::RF_Public);
				GenericPipeline->AdjustSettingsForContext(ContextParams);
				ImportAssetParameters.OverridePipelines.Add(GenericPipeline);
			}
		}
	}

 	FString ImportAssetPath = TEXT("/Engine/TempEditor/Interchange/") + FGuid::NewGuid().ToString(EGuidFormats::Base36Encoded);

	UE::Interchange::FAssetImportResultRef AssetImportResult = bAsync 
		? InterchangeManager.ImportAssetAsync(ImportAssetPath, SourceData, ImportAssetParameters)
		: InterchangeManager.ImportAssetWithResult(ImportAssetPath, SourceData, ImportAssetParameters);

	FString SourceDataFilename = SourceData->GetFilename();
	if (SkeletalMesh)
	{
		AssetImportResult->OnDone([Promise, SkeletalMesh, LodIndex, SourceDataFilename, ImportAssetPath](UE::Interchange::FImportResult& ImportResult)
			{
				USkeletalMesh* SourceSkeletalMesh = Cast< USkeletalMesh >(ImportResult.GetFirstAssetOfClass(USkeletalMesh::StaticClass()));

				if(SourceSkeletalMesh)
				{
					//Make sure we can modify the skeletalmesh properties
					FSkinnedAssetAsyncBuildScope AsyncBuildScope(SkeletalMesh);
					Promise->SetValue(FLODUtilities::SetCustomLOD(SkeletalMesh, SourceSkeletalMesh, LodIndex, SourceDataFilename));
				}
				else
				{
					Promise->SetValue(false);
				}
				UE::Interchange::Private::DeletePathAssets(ImportAssetPath);
			});
	}
	else if (StaticMesh)
	{
		AssetImportResult->OnDone([Promise, StaticMesh, LodIndex, SourceDataFilename, ImportAssetPath](UE::Interchange::FImportResult& ImportResult)
			{
				UStaticMesh* SourceStaticMesh = Cast< UStaticMesh >(ImportResult.GetFirstAssetOfClass(UStaticMesh::StaticClass()));
				if(SourceStaticMesh)
				{
					// If an imported static mesh does not have LODs, UEFN is setting LOD group to 'Default'.
					// Therefore creating at least 2 more LODs. But, FStaticMeshEngineData::SetCustomLOD is using the targeted LOD index from the source
					// static mesh if this one exists. If a LOD group is added, the source model at this index does not exist. Hence the failure.
					// To circumvent any potential LOD addition after import, make sure the imported mesh has only LOD0 which is the one requested
					for (int32 LODIndex = SourceStaticMesh->GetNumLODs() - 1; LODIndex > 0; --LODIndex)
					{
						SourceStaticMesh->GetPartial<FStaticMeshEditorData>().RemoveSourceModel(LODIndex);
					}
					Promise->SetValue(StaticMesh->GetPartial<FStaticMeshEngineData>().SetCustomLOD(SourceStaticMesh, LodIndex, SourceDataFilename));
				}
				else
				{
					Promise->SetValue(false);
				}
				UE::Interchange::Private::DeletePathAssets(ImportAssetPath);
			});
	}

	return Promise->GetFuture();
#else
	Promise->SetValue(false);
	return Promise->GetFuture();
#endif
}

TFuture<bool> UInterchangeMeshUtilities::ImportMorphTarget(USkeletalMesh* SkeletalMesh, const int32 LodIndex, const UInterchangeSourceData* SourceData, bool bAsync, const FString& MorphTargetName)
{
	TSharedPtr<TPromise<bool>> Promise = MakeShared<TPromise<bool>>();

#if WITH_EDITOR
	auto ExitNoImport = [&Promise]()
		{
			Promise->SetValue(false);
			FNotificationInfo NotificationInfo(FText::GetEmpty());
			NotificationInfo.ExpireDuration = 5.0f;
			NotificationInfo.bUseSuccessFailIcons = true;
			NotificationInfo.Text = NSLOCTEXT("InterchangeMeshUtilities", "ImportMorphTargetFail", "Fail importing morph target!");
			if (TSharedPtr<SNotificationItem> NotificationPtr = FSlateNotificationManager::Get().AddNotification(NotificationInfo))
			{
				NotificationPtr->SetCompletionState(SNotificationItem::CS_Fail);
			}
			return Promise->GetFuture();
		};

	if (!SkeletalMesh)
	{
		UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::ImportMorphTarget: Cannot import morph targets, invalid skeletal mesh.");
		return ExitNoImport();
	}

	UInterchangeManager& InterchangeManager = UInterchangeManager::GetInterchangeManager();

	UInterchangeAssetImportData* InterchangeAssetImportData = nullptr;
	EInterchangePipelineContext ImportType = MorphTargetName.IsEmpty() ? EInterchangePipelineContext::AssetCustomMorphTargetImport : EInterchangePipelineContext::AssetCustomMorphTargetReImport;
	UObject* SourceImportData = nullptr;
	SourceImportData = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetAssetImportData();
	InterchangeAssetImportData = Cast<UInterchangeAssetImportData>(SourceImportData);
	if (LodIndex > SkeletalMesh->GetLODNum())
	{
		UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::ImportMorphTarget: Cannot import morph targets, invalid skeletal mesh LOD index %d.", LodIndex);
		return ExitNoImport();
	}

	const bool bInterchangeCanImportSourceData = InterchangeManager.CanTranslateSourceData(SourceData);

	if (!bInterchangeCanImportSourceData)
	{
		UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::ImportMorphTarget: Cannot import skeletal mesh morph targets, no interchange translator support this source file. [%ls]", *(SourceData->GetFilename()));
		return ExitNoImport();
	}

	//Convert the asset import data if needed
	if (!InterchangeAssetImportData)
	{
		//Try to convert the asset import data
		InterchangeManager.ConvertImportData(SourceImportData, UInterchangeAssetImportData::StaticClass(), reinterpret_cast<UObject**>(&InterchangeAssetImportData));
	}

	FImportAssetParameters ImportAssetParameters;
	ImportAssetParameters.bIsAutomated = true;
	FInterchangePipelineContextParams ContextParams;
	ContextParams.ContextType = ImportType;
	ContextParams.ImportObjectType = USkeletalMesh::StaticClass();
	if (InterchangeAssetImportData)
	{
		TArray<UObject*> Pipelines = InterchangeAssetImportData->GetPipelines();
		for (UObject* SelectedPipeline : Pipelines)
		{
			UInterchangePipelineBase* GeneratedPipeline = nullptr;
			if (UInterchangePythonPipelineAsset* PythonPipelineAsset = Cast<UInterchangePythonPipelineAsset>(SelectedPipeline))
			{
				GeneratedPipeline = Cast<UInterchangePipelineBase>(StaticDuplicateObject(PythonPipelineAsset->GeneratedPipeline, GetTransientPackage()));
			}
			else
			{
				GeneratedPipeline = Cast<UInterchangePipelineBase>(StaticDuplicateObject(SelectedPipeline, GetTransientPackage()));
			}
			if (ensure(GeneratedPipeline))
			{
				GeneratedPipeline->AdjustSettingsForContext(ContextParams);
				ImportAssetParameters.OverridePipelines.Add(GeneratedPipeline);
			}
		}
	}
	else
	{
		//Create import data
		InterchangeAssetImportData = NewObject<UInterchangeAssetImportData>();

		if (const UClass* GenericPipelineClass = UE::Interchange::FPresetAssetUtilities::GetGenericPipelineClass().LoadSynchronous())
		{
			if (UInterchangePipelineBase* GenericPipeline = NewObject<UInterchangePipelineBase>(GetTransientPackage(), GenericPipelineClass))
			{
				GenericPipeline->ClearFlags(EObjectFlags::RF_Standalone | EObjectFlags::RF_Public);
				GenericPipeline->AdjustSettingsForContext(ContextParams);
				ImportAssetParameters.OverridePipelines.Add(GenericPipeline);
			}
		}
	}

	FString ImportAssetPath = TEXT("/Engine/TempEditor/Interchange/") + FGuid::NewGuid().ToString(EGuidFormats::Base36Encoded);

	UE::Interchange::FAssetImportResultRef AssetImportResult = bAsync
		? InterchangeManager.ImportAssetAsync(ImportAssetPath, SourceData, ImportAssetParameters)
		: InterchangeManager.ImportAssetWithResult(ImportAssetPath, SourceData, ImportAssetParameters);

	FString SourceDataFilename = SourceData->GetFilename();
	AssetImportResult->OnDone([Promise, SkeletalMesh, LodIndex, SourceDataFilename, ImportAssetPath, bAsync, MorphTargetName](UE::Interchange::FImportResult& ImportResult)
		{
			UStaticMesh* SourceStaticMesh = Cast< UStaticMesh >(ImportResult.GetFirstAssetOfClass(UStaticMesh::StaticClass()));

			auto LambdaCleanup = [&Promise, &ImportAssetPath](bool bResult)
				{
					UE::Interchange::Private::DeletePathAssets(ImportAssetPath);
					Promise->SetValue(bResult);
					FNotificationInfo NotificationInfo(FText::GetEmpty());
					NotificationInfo.ExpireDuration = 5.0f;
					NotificationInfo.bUseSuccessFailIcons = true;
					NotificationInfo.Text = bResult
						? NSLOCTEXT("InterchangeMeshUtilities", "ImportMorphTargetSuccessful", "Morph target imported successfully!")
						: NSLOCTEXT("InterchangeMeshUtilities", "ImportMorphTargetFail", "Fail importing morph target!");
					TSharedPtr<SNotificationItem> NotificationPtr = FSlateNotificationManager::Get().AddNotification(NotificationInfo);
					if (NotificationPtr)
					{
						NotificationPtr->SetCompletionState(bResult ? SNotificationItem::CS_Success : SNotificationItem::CS_Fail);
					}
				};

			if (SourceStaticMesh)
			{
				FStaticMeshEditorData& SourceEditorData = SourceStaticMesh->GetPartial<FStaticMeshEditorData>();
				const int32 SourceLodCount = SourceEditorData.GetNumSourceModels();
				if (SourceLodCount == 0)
				{
					UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::ImportMorphTarget: Cannot import skeletal mesh morph targets, There was no geometry in the provided source file. [%ls]", *(SourceDataFilename));
					LambdaCleanup(false);
					return;
				}
				const int32 SourceLodIndex = SourceEditorData.IsMeshDescriptionValid(LodIndex) ? LodIndex : 0;
				FMeshDescription* SourceMeshDescription = SourceEditorData.GetMeshDescription(SourceLodIndex);
				if (!SourceMeshDescription)
				{
					UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::ImportMorphTarget: Cannot import skeletal mesh morph targets, There was no geometry for LOD index %d in the provided source file. [%ls]", LodIndex, *(SourceDataFilename));
					LambdaCleanup(false);
					return;
				}
				FMeshDescription* TargetMeshDescription = SkeletalMesh->GetMeshDescription(LodIndex);
				if (!TargetMeshDescription)
				{
					UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::ImportMorphTarget: Cannot import morph targets, missing skeletal mesh geometry for LOD index %d.", LodIndex);
					LambdaCleanup(false);
					return;
				}
				if (SourceMeshDescription->Vertices().Num() != TargetMeshDescription->Vertices().Num())
				{
					UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::ImportMorphTarget: Cannot import morph targets, the imported morph target geometry don't match target skeletal mesh geometry topology. (LOD index %d)", LodIndex);
					LambdaCleanup(false);
					return;
				}

#if WITH_EDITORONLY_DATA
				FSkeletalMeshLODInfo* LodInfo = SkeletalMesh->GetLODInfo(LodIndex);
				if (!ensure(LodInfo))
				{
					UE_LOGF(LogInterchangeEngine, Warning, "FInterchangeMeshUtilities::ImportMorphTarget: Cannot import morph targets, the skeletal mesh LOD info do not exist. (LOD index %d)", LodIndex);
					LambdaCleanup(false);
					return;
				}
#endif //WITH_EDITORONLY_DATA

				//Use the provided MorphTargetName if not empty. Existing name will force a re-import
				const FString ImportedMorphTargetString = MorphTargetName.IsEmpty() ? SourceStaticMesh->GetName() : MorphTargetName;
				const FName ImportedMorphTargetName = FName(*ImportedMorphTargetString);

				FSkeletalMeshAttributes TargetAttributes(*TargetMeshDescription);
				if (!TargetAttributes.GetMorphTargetNames().Contains(ImportedMorphTargetName))
				{
					TargetAttributes.RegisterMorphTargetAttribute(ImportedMorphTargetName, false);
				}
				TVertexAttributesRef<FVector3f> TargetMorphTargetPosDeltaAttribute = TargetAttributes.GetVertexMorphPositionDelta(ImportedMorphTargetName);
				TVertexAttributesConstRef<FVector3f> TargetVertexPositions = TargetAttributes.GetVertexPositions();

				FStaticMeshConstAttributes SourceAttributes(*SourceMeshDescription);
				TVertexAttributesConstRef<FVector3f> SourceVertexPositions = SourceAttributes.GetVertexPositions();

				//Populate the deltas in the target mesh description
				for (FVertexID VertexID : SourceMeshDescription->Vertices().GetElementIDs())
				{
					TargetMorphTargetPosDeltaAttribute[VertexID] = SourceVertexPositions[VertexID] - TargetVertexPositions[VertexID];
				}

				//Commit the modified LodImportData
				{
					FScopedSkeletalMeshPostEditChange ScopePostEditChange(SkeletalMesh);
					SkeletalMesh->PreEditChange(nullptr);

#if WITH_EDITORONLY_DATA
					//Add the mapping to the lod info so we can re-import the morph target
					LodInfo->ImportedMorphTargetSourceFilename.FindOrAdd(ImportedMorphTargetString).SetSourceFilename(SourceDataFilename);
#endif //WITH_EDITORONLY_DATA

					SkeletalMesh->CommitMeshDescription(LodIndex);
				}
				
				//Wait until the skeletal mesh compilation is done
				if (!bAsync)
				{
					FAssetCompilingManager::Get().FinishCompilationForObjects({ SkeletalMesh });
				}

				//Set the promise to success
				LambdaCleanup(true);
			}
			else
			{

				LambdaCleanup(false);
			}
		});

	return Promise->GetFuture();
#else
	Promise->SetValue(false);
	return Promise->GetFuture();
#endif
}
