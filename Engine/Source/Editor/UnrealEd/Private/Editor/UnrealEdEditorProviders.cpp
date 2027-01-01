// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// UnrealEd-side implementations of the Engine editor-provider interfaces. Each impl forwards to
// the real GEditor / GUnrealEd / FEditorFileUtils logic.

#include "Editor/UnrealEdEditorProviders.h"

#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Editor/UnrealEdEngine.h"
#include "Editor/UnrealEdTypes.h"
#include "Editor/Transactor.h"
#include "EditorViewportClient.h"
#include "LevelEditorViewport.h"
#include "FileHelpers.h"
#include "Selection.h"
#include "Editor/AssetReferenceFilter.h"
#include "AssetRegistry/AssetData.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Subsystems/EditorActorSubsystem.h"
#include "Subsystems/EditorAssetSubsystem.h"
#include "UnrealClient.h"
#include "Components/ActorComponent.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Kismet2/ComponentEditorUtils.h"
#include "Kismet2/CompilerResultsLog.h"
#include "EdGraph/EdGraph.h"
#include "EditorLevelUtils.h"
#include "ObjectTools.h"
#include "PackageTools.h"
#include "EditorCategoryUtils.h"
#include "EditorActorFolders.h"
#include "Subsystems/ActorEditorContextSubsystem.h"
#include "AnimationEditorUtils.h"
#include "DataTableEditorUtils.h"
#include "CurveTableEditorUtils.h"
#include "EditorDirectories.h"

#include "Editor/IEditorWorldProvider.h"
#include "Editor/IEditorSelectionProvider.h"
#include "Editor/IEditorTransactionProvider.h"
#include "Editor/IEditorViewportProvider.h"
#include "Editor/IEditorPreviewPlatformProvider.h"
#include "Editor/IEditorAssetProvider.h"
#include "Editor/IEditorSaveProvider.h"
#include "Editor/IEditorComponentUtilsProvider.h"
#include "Editor/IEditorObjectToolsProvider.h"
#include "Editor/IEditorLevelUtilsProvider.h"
#include "Editor/IEditorPackageToolsProvider.h"
#include "Editor/IEditorCategoryUtilsProvider.h"
#include "Editor/IEditorActorFoldersProvider.h"
#include "Editor/IEditorActorEditorContextProvider.h"
#include "Editor/IEditorAnimationEditorUtilsProvider.h"
#include "Editor/IEditorDataTableEditorUtilsProvider.h"
#include "Editor/IEditorCurveTableEditorUtilsProvider.h"
#include "Editor/IEditorDirectoriesProvider.h"
#include "Editor/IEditorConfigProvider.h"
#include "Editor/IEditorStaticLightingProvider.h"
#include "Editor/IEditorAssetFactoryProvider.h"
#include "Editor/IEditorMiscProvider.h"
#include "Editor/IEditorEngineProvider.h"
#include "Kismet2/BlueprintGraphBridge.h"

#include "UnrealEdGlobals.h"
#include "WorldPartition/StaticLightingData/StaticLightingDescriptors.h"
#include "Engine/MapBuildDataRegistry.h"
#include "LightMap.h"
#include "ModelLight.h"
#include "StaticMeshLight.h"
#include "StaticLighting.h"
#include "StaticMeshResources.h"
#include "Engine/StaticMesh.h"
#include "Components/LightComponent.h"
#include "Components/ModelComponent.h"
#include "Lightmass/LightmappedSurfaceCollection.h"
#include "Lightmass/Lightmass.h"
#include "StaticLightingSystem/StaticLightingPrivate.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Factories/CSVImportFactory.h"
#include "Factories/BlueprintFactory.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Engine/Blueprint.h"
#include "Editor/EditorEngineDelegates.h"
#include "ImportUtils/PlayInEditorImportPrompt.h"
#include "WorldPersistentFolders.h"
#include "ReferencedAssetsUtils.h"
#include "WorldPartition/WorldPartitionHLODsBuilder.h"
#include "WorldPartition/HLOD/HLODCreationFilter.h"
#include "EditorWorldUtils.h"
#include "Dialogs/Dialogs.h"
#include "Kismet2/DebuggerCommands.h"
#include "MaterialEditor/PreviewMaterial.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialExpression.h"
#include "EdGraph/EdGraphSchema.h"
#include "Animation/DebugSkelMeshComponent.h"
#include "ThumbnailRendering/WorldThumbnailInfo.h"
#include "ThumbnailRendering/SceneThumbnailInfoWithPrimitive.h"
#include "GameFramework/Actor.h"
#include "Components/SceneComponent.h"

#include "HierarchicalLOD.h"
#include "HLOD/HLODSetup.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "Settings/LevelEditorPlayNetworkEmulationSettings.h"
#include "Settings/LevelEditorViewportSettings.h"
#include "Settings/LevelEditorMiscSettings.h"
#include "Settings/EditorStyleSettings.h"
#include "Settings/EditorLoadingSavingSettings.h"
#include "Settings/AnimBlueprintSettings.h"
#include "Editor/EditorPerProjectUserSettings.h"
#include "Materials/MaterialInterface.h"

// Global (file-scope) lightmap-sample debug selection, defined in StaticLightingDebug.cpp.
// Declared outside any namespace so it binds to ::GCurrentSelectedLightmapSample rather than
// creating a stray UE::Editor::Private::GCurrentSelectedLightmapSample twin.
UNREALED_API extern FSelectedLightmapSample GCurrentSelectedLightmapSample;

namespace UE::Editor::Private
{

// ---------------------------------------------------------------------------
// World (A2 + A10 timer)
// ---------------------------------------------------------------------------
class FEditorWorldProviderImpl final : public IEditorWorldProvider
{
public:
	virtual UWorld* GetEditorWorld() const override
	{
		return GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	}

	virtual bool HasPIEWorldContext() const override
	{
		return GEditor && GEditor->GetPIEWorldContext() != nullptr;
	}

	virtual FTimerManager* GetEditorTimerManager() const override
	{
		// TimerManager is created by UEditorEngine::InitEditor, which an engine registering these through RegisterEditorProviders may not run
		return GEditor && GEditor->IsTimerManagerValid() ? &GEditor->GetTimerManager().Get() : nullptr;
	}
};

// ---------------------------------------------------------------------------
// Selection (A4)
// ---------------------------------------------------------------------------
class FEditorSelectionProviderImpl final : public IEditorSelectionProvider
{
public:
	virtual void SelectActor(AActor* Actor, bool bInSelected, bool bNotify, bool bSelectEvenIfHidden, bool bForceRefresh) override
	{
		GEditor->SelectActor(Actor, bInSelected, bNotify, bSelectEvenIfHidden, bForceRefresh);
	}

	virtual void SelectComponent(UActorComponent* Component, bool bInSelected, bool bNotify, bool bSelectEvenIfHidden) override
	{
		GEditor->SelectComponent(Component, bInSelected, bNotify, bSelectEvenIfHidden);
	}

	virtual void SelectNone(bool bNoteSelectionChange, bool bDeselectBSPSurfs, bool bWarnAboutManyActors) override
	{
		GEditor->SelectNone(bNoteSelectionChange, bDeselectBSPSurfs, bWarnAboutManyActors);
	}

	virtual void NoteSelectionChange(bool bNotify) override
	{
		GEditor->NoteSelectionChange(bNotify);
	}

	virtual void GetSelectedActors(TArray<AActor*>& OutActors) const override
	{
		OutActors.Reset();
		if (USelection* Selection = GEditor->GetSelectedActors())
		{
			for (FSelectionIterator It(*Selection); It; ++It)
			{
				if (AActor* Actor = Cast<AActor>(*It))
				{
					OutActors.Add(Actor);
				}
			}
		}
	}

	virtual UObject* GetFirstSelectedObjectOfClass(const UClass* ObjectClass) const override
	{
		if (USelection* Selection = GEditor->GetSelectedObjects())
		{
			return Selection->GetTop(ObjectClass);
		}
		return nullptr;
	}

	virtual void BeginBatchSelectActors() override
	{
		if (USelection* Selection = GEditor->GetSelectedActors())
		{
			Selection->BeginBatchSelectOperation();
		}
	}

	virtual void EndBatchSelectActors(bool bNotify) override
	{
		if (USelection* Selection = GEditor->GetSelectedActors())
		{
			Selection->EndBatchSelectOperation(bNotify);
		}
	}

	virtual bool DeleteActorsViaEditor(const TArray<AActor*>& InActorsToDelete, UWorld* InWorld, bool& bOutHandled) override
	{
		if (GUnrealEd && GUnrealEd->GetSelectedActors() && GUnrealEd->GetSelectedActors()->GetElementSelectionSet())
		{
			bOutHandled = true;
			return GUnrealEd->DeleteActors(InActorsToDelete, InWorld, GUnrealEd->GetSelectedActors()->GetElementSelectionSet());
		}
		bOutHandled = false;
		return false;
	}
};

// ---------------------------------------------------------------------------
// Transaction (A5)
// ---------------------------------------------------------------------------
class FEditorTransactionProviderImpl final : public IEditorTransactionProvider
{
public:
	virtual int32 BeginTransaction(const FText& Description) override { return GEditor->BeginTransaction(Description); }
	virtual int32 EndTransaction() override { return GEditor->EndTransaction(); }
	virtual void ResetTransaction(const FText& Reason) override { GEditor->ResetTransaction(Reason); }
	// Trans is created by UEditorEngine::Init, which an engine registering these through RegisterEditorProviders may not run
	virtual bool IsObjectTransacting(const UObject* Object) const override { return GEditor->Trans && GEditor->Trans->IsObjectTransacting(Object); }
};

// ---------------------------------------------------------------------------
// Viewport (A6 + A12)
// ---------------------------------------------------------------------------
class FEditorViewportProviderImpl final : public IEditorViewportProvider
{
public:
	virtual void RedrawLevelEditingViewports(bool bInvalidateHitProxies) override { GEditor->RedrawLevelEditingViewports(bInvalidateHitProxies); }
	virtual void RedrawAllViewports(bool bInvalidateHitProxies) override { GEditor->RedrawAllViewports(bInvalidateHitProxies); }
	virtual void RebuildAlteredBSP() override { GEditor->RebuildAlteredBSP(); }
	virtual void RebuildLevel(ULevel& Level) override { GEditor->RebuildLevel(Level); }
	virtual void RebuildStaticNavigableGeometry(ULevel* Level) override { GEditor->RebuildStaticNavigableGeometry(Level); }
	virtual void SetPivot(FVector NewPivot, bool bSnapPivotToGrid, bool bIgnoreAxis, bool bAssignPivot) override
	{
		GEditor->SetPivot(NewPivot, bSnapPivotToGrid, bIgnoreAxis, bAssignPivot);
	}

	virtual void SetPivotMovedIndependently(bool bMovedIndependently) override
	{
		if (GUnrealEd)
		{
			GUnrealEd->SetPivotMovedIndependently(bMovedIndependently);
		}
	}

	virtual bool IsActiveViewportSimulateInEditor() const override
	{
		return GEditor && GEditor->bIsSimulatingInEditor
			&& GCurrentLevelEditingViewportClient
			&& GCurrentLevelEditingViewportClient->IsSimulateInEditorViewport();
	}

	virtual bool GetActiveViewportViewTransform(FVector& OutViewLocation, FRotator& OutViewRotation) const override
	{
		if (GCurrentLevelEditingViewportClient)
		{
			OutViewLocation = GCurrentLevelEditingViewportClient->GetViewLocation();
			OutViewRotation = GCurrentLevelEditingViewportClient->GetViewRotation();
			return true;
		}
		return false;
	}

	virtual FOnPostBugItGoCalledDelegate& OnPostBugItGoCalled() override
	{
		// UEditorEngine::FPostBugItGoCalled and FOnPostBugItGoCalledDelegate are the same
		// TMulticastDelegate<void(const FVector&, const FRotator&)> instantiation.
		return GEditor->OnPostBugItGoCalled();
	}

	virtual void BroadcastHLODTransitionScreenSizeChanged() override { GEditor->BroadcastHLODTransitionScreenSizeChanged(); }
	virtual void BroadcastHLODLevelsArrayChanged() override { GEditor->BroadcastHLODLevelsArrayChanged(); }

	virtual FViewport* PrepareAudioDebugViewport(UWorld* World, const FText& SystemDisplayName, bool bEnable) override
	{
		if (!GEditor)
		{
			return nullptr;
		}

		const TArray<FLevelEditorViewportClient*>& LevelViewportClients = GEditor->GetLevelViewportClients();
		for (FLevelEditorViewportClient* ViewportClient : LevelViewportClients)
		{
			if (ViewportClient && ViewportClient->Viewport)
			{
				UWorld* EditorWorld = ViewportClient->GetWorld();
				if (EditorWorld && EditorWorld == World)
				{
					if (bEnable)
					{
						ViewportClient->AddRealtimeOverride(true, SystemDisplayName);
					}
					ViewportClient->RemoveRealtimeOverride(SystemDisplayName);
					return ViewportClient->Viewport;
				}
			}
		}
		return nullptr;
	}

	virtual bool GetNaniteDebugMousePos(FVector2f& OutMousePos, FIntPoint& OutScreenSize) const override
	{
		if (GCurrentLevelEditingViewportClient && GCurrentLevelEditingViewportClient->Viewport)
		{
			FViewport* Viewport = GCurrentLevelEditingViewportClient->Viewport;
			bool bValidPosition = false;
			if (Viewport->IsCursorVisible())
			{
				OutMousePos.X = Viewport->GetMouseX();
				OutMousePos.Y = Viewport->GetMouseY();
				bValidPosition = true;
			}
			OutScreenSize = Viewport->GetSizeXY();
			return bValidPosition;
		}
		return false;
	}
};

// ---------------------------------------------------------------------------
// Preview platform (A8)
// ---------------------------------------------------------------------------
class FEditorPreviewPlatformProviderImpl final : public IEditorPreviewPlatformProvider
{
public:
	virtual bool IsPreviewPlatformActive() const override { return GEditor->IsPreviewPlatformActive(); }
	virtual bool GetAllowConstrainedAspectRatioInPreview() const override { return GEditor->GetAllowConstrainedAspectRatioInPreview(); }
	virtual bool GetFlipConstrainedAspectRatioInPreview() const override { return GEditor->GetFlipConstrainedAspectRatioInPreview(); }
	virtual float GetPreviewConstrainedAspectRatio() const override { return GEditor->PreviewPlatform.GetConstrainedAspectRatio(); }
	virtual FVector4f GetPreviewSafeZones() const override { return GEditor->PreviewPlatform.GetSafeZones(); }
	virtual const FPreviewDeviceScreenGeometry& GetPreviewDeviceGeometry() const override { return GEditor->PreviewPlatform.PreviewDeviceGeometry; }
	virtual int32 GetPreviewBaseOrientation() const override { return GEditor->PreviewPlatform.GetPreviewBaseOrientation(); }
	virtual int32 GetPreviewOrientationInPreview() const override { return GEditor->GetPreviewOrientationInPreview(); }
	virtual bool GetShowPreviewDeviceGeometryInPreview() const override { return GEditor->GetShowPreviewDeviceGeometryInPreview(); }
	virtual bool GetShowPreviewDeviceSafeZonesInPreview() const override { return GEditor->GetShowPreviewDeviceSafeZonesInPreview(); }
	virtual void TogglePreviewPlatform() override { GEditor->TogglePreviewPlatform(); }
	virtual void BuildReflectionCaptures() override { GEditor->BuildReflectionCaptures(); }
};

// ---------------------------------------------------------------------------
// Asset (A3-asset + A11 + misc subsystems)
// ---------------------------------------------------------------------------
class FEditorAssetProviderImpl final : public IEditorAssetProvider
{
public:
	virtual bool OpenEditorForAsset(UObject* Asset) override
	{
		if (UAssetEditorSubsystem* Sub = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr)
		{
			return Sub->OpenEditorForAsset(Asset);
		}
		return false;
	}

	virtual bool HasEditorForAsset(UObject* Asset, bool bFocusIfOpen) const override
	{
		if (UAssetEditorSubsystem* Sub = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr)
		{
			return Sub->FindEditorForAsset(Asset, bFocusIfOpen) != nullptr;
		}
		return false;
	}

	virtual int32 GetNumEditorsForAsset(UObject* Asset) const override
	{
		if (UAssetEditorSubsystem* Sub = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr)
		{
			return Sub->FindEditorsForAsset(Asset).Num();
		}
		return 0;
	}

	virtual TArray<UObject*> GetAllEditedAssets() const override
	{
		if (UAssetEditorSubsystem* Sub = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr)
		{
			return Sub->GetAllEditedAssets();
		}
		return {};
	}

	virtual bool DestroyActor(AActor* ActorToDestroy) override
	{
		if (UEditorActorSubsystem* Sub = GEditor ? GEditor->GetEditorSubsystem<UEditorActorSubsystem>() : nullptr)
		{
			return Sub->DestroyActor(ActorToDestroy);
		}
		return false;
	}

	virtual void CloseAllEditorsForAsset(UObject* Asset) override
	{
		if (UAssetEditorSubsystem* Sub = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr)
		{
			Sub->CloseAllEditorsForAsset(Asset);
		}
	}

	virtual bool DoesAssetExist(const FString& AssetPath) const override
	{
		if (UEditorAssetSubsystem* Sub = GEditor ? GEditor->GetEditorSubsystem<UEditorAssetSubsystem>() : nullptr)
		{
			return Sub->DoesAssetExist(AssetPath);
		}
		return false;
	}

	virtual bool PassesAssetReferenceFilter(const FAssetData& ReferencingAsset, const FAssetData& TargetAsset, FText* OutFailureReason) const override
	{
		if (!GEditor)
		{
			return true;
		}

		FAssetReferenceFilterContext Context;
		Context.AddReferencingAsset(ReferencingAsset);
		TSharedPtr<IAssetReferenceFilter> Filter = GEditor->MakeAssetReferenceFilter(Context);
		return Filter.IsValid() ? Filter->PassesFilter(TargetAsset, OutFailureReason) : true;
	}
};

// ---------------------------------------------------------------------------
// Save (A9 + FEditorFileUtils)
// ---------------------------------------------------------------------------
class FEditorSaveProviderImpl final : public IEditorSaveProvider
{
public:
	virtual bool InitializePhysicsSceneForSaveIfNecessary(UWorld* World, bool& bOutForceInitialized) override
	{
		return GEditor->InitializePhysicsSceneForSaveIfNecessary(World, bOutForceInitialized);
	}

	virtual void CleanupPhysicsSceneThatWasInitializedForSave(UWorld* World, bool bForceInitialized) override
	{
		GEditor->CleanupPhysicsSceneThatWasInitializedForSave(World, bForceInitialized);
	}

	virtual bool PromptForCheckoutAndSave(const TArray<UPackage*>& PackagesToSave, bool bCheckDirty, bool bPromptToSave, TArray<UPackage*>* OutFailedPackages) override
	{
		return FEditorFileUtils::PromptForCheckoutAndSave(PackagesToSave, bCheckDirty, bPromptToSave, OutFailedPackages) == FEditorFileUtils::PR_Success;
	}

	virtual void GetDirtyPackages(TArray<UPackage*>& OutDirtyPackages, TFunctionRef<bool(UPackage*)> ShouldIgnorePackage) const override
	{
		FEditorFileUtils::GetDirtyPackages(OutDirtyPackages, ShouldIgnorePackage);
	}

	virtual bool SaveDirtyPackages(bool bPromptUserToSave, bool bSaveMapPackages, bool bSaveContentPackages, bool bFastSave, bool bNotifyNoPackagesSaved, bool bCanBeDeclined, bool* bOutPackagesNeededSaving, TFunctionRef<bool(UPackage*)> ShouldIgnorePackage) override
	{
		return FEditorFileUtils::SaveDirtyPackages(bPromptUserToSave, bSaveMapPackages, bSaveContentPackages, bFastSave, bNotifyNoPackagesSaved, bCanBeDeclined, bOutPackagesNeededSaving, ShouldIgnorePackage);
	}

	virtual void FindAllPackageFiles(TArray<FString>& OutPackages) const override
	{
		FEditorFileUtils::FindAllPackageFiles(OutPackages);
	}

	virtual bool IsMapPackageAsset(const FString& ObjectPath) const override
	{
		return FEditorFileUtils::IsMapPackageAsset(ObjectPath);
	}
};

// The Kismet2-utils providers (FEditorBlueprintUtilsProviderImpl / FEditorEnumUtilsProviderImpl /
// FEditorKismetUtilsProviderImpl / FEditorKismetDebugProviderImpl) and FBlueprintGraphBridgeImpl
// relocated to BlueprintGraph (Editor/BlueprintGraphEditorProviders.cpp) when the UnrealEd->
// BlueprintGraph link dependency was cut; they bind at BlueprintGraph DLL static-init.

// ---------------------------------------------------------------------------
// Component editor utils (FComponentEditorUtils)
// ---------------------------------------------------------------------------
class FEditorComponentUtilsProviderImpl final : public IEditorComponentUtilsProvider
{
public:
	virtual UActorComponent* FindMatchingComponent(const UActorComponent* ComponentInstance, const TInlineComponentArray<UActorComponent*>& ComponentList) override
	{
		return FComponentEditorUtils::FindMatchingComponent(ComponentInstance, ComponentList);
	}
	virtual FString GenerateValidVariableName(TSubclassOf<UActorComponent> InComponentClass, AActor* ComponentOwner) override { return FComponentEditorUtils::GenerateValidVariableName(InComponentClass, ComponentOwner); }
	virtual FProperty* GetPropertyForEditableNativeComponent(const UActorComponent* NativeComponent) override { return FComponentEditorUtils::GetPropertyForEditableNativeComponent(NativeComponent); }
	virtual bool IsValidVariableNameString(const UActorComponent* InComponent, const FString& InString) override { return FComponentEditorUtils::IsValidVariableNameString(InComponent, InString); }
};

// ---------------------------------------------------------------------------
// ObjectTools
// ---------------------------------------------------------------------------
class FEditorObjectToolsProviderImpl final : public IEditorObjectToolsProvider
{
public:
	virtual int32 DeleteObjectsUnchecked(const TArray<UObject*>& ObjectsToDelete) override { return ObjectTools::DeleteObjectsUnchecked(ObjectsToDelete); }
	virtual bool IsObjectBrowsable(UObject* Obj) override { return ObjectTools::IsObjectBrowsable(Obj); }
	virtual FString SanitizeObjectName(const FString& InObjectName) override { return ObjectTools::SanitizeObjectName(InObjectName); }
};

// ---------------------------------------------------------------------------
// EditorLevelUtils (UEditorLevelUtils)
// ---------------------------------------------------------------------------
class FEditorLevelUtilsProviderImpl final : public IEditorLevelUtilsProvider
{
public:
	virtual int32 MoveActorsToLevel(const TArray<AActor*>& ActorsToMove, ULevel* DestLevel, bool bWarnAboutReferences, bool bWarnAboutRenaming, bool bMoveAllOrFail, TArray<AActor*>* OutActors) override
	{
		return UEditorLevelUtils::MoveActorsToLevel(ActorsToMove, DestLevel, bWarnAboutReferences, bWarnAboutRenaming, bMoveAllOrFail, OutActors);
	}
	virtual int32 CopyActorsToLevel(const TArray<AActor*>& ActorsToMove, ULevel* DestLevel, bool bWarnAboutReferences, bool bWarnAboutRenaming, bool bMoveAllOrFail, TArray<AActor*>* OutActors) override
	{
		return UEditorLevelUtils::CopyActorsToLevel(ActorsToMove, DestLevel, bWarnAboutReferences, bWarnAboutRenaming, bMoveAllOrFail, OutActors);
	}
	virtual bool RemoveLevelFromWorld(ULevel* InLevel, bool bClearSelection, bool bResetTransBuffer) override { return UEditorLevelUtils::RemoveLevelFromWorld(InLevel, bClearSelection, bResetTransBuffer); }
	virtual bool RemoveLevelsFromWorld(TArray<ULevel*> InLevels, bool bClearSelection, bool bResetTransBuffer) override { return UEditorLevelUtils::RemoveLevelsFromWorld(InLevels, bClearSelection, bResetTransBuffer); }
	virtual void AddOnMoveActorsToLevel(UObject* InUserObject, TFunction<void(const TArray<AActor*>&, const ULevel*)> Callback) override
	{
		UEditorLevelUtils::OnMoveActorsToLevelEvent.AddWeakLambda(InUserObject, MoveTemp(Callback));
	}
	virtual void RemoveOnMoveActorsToLevelByObject(const void* InUserObject) override { UEditorLevelUtils::OnMoveActorsToLevelEvent.RemoveAll(InUserObject); }
	virtual ULevelStreaming* AddLevelToWorld(UWorld* InWorld, const FAddLevelToWorldParams& InParams) override
	{
		return UEditorLevelUtils::AddLevelToWorld(InWorld, InParams);
	}
	virtual ULevelStreaming* CreateNewStreamingLevelForWorld(UWorld& InWorld, const FCreateNewStreamingLevelForWorldParams& InParams) override
	{
		return UEditorLevelUtils::CreateNewStreamingLevelForWorld(InWorld, InParams);
	}
};

// ---------------------------------------------------------------------------
// PackageTools (UPackageTools)
// ---------------------------------------------------------------------------
class FEditorPackageToolsProviderImpl final : public IEditorPackageToolsProvider
{
public:
	virtual bool UnloadPackages(const TArray<UPackage*>& PackagesToUnload) override { return UPackageTools::UnloadPackages(PackagesToUnload); }
	virtual FString SanitizePackageName(const FString& InPackageName) override { return UPackageTools::SanitizePackageName(InPackageName); }
	virtual bool ReloadPackagesAssumePositive(const TArray<UPackage*>& PackagesToReload, FText& OutErrorMessage) override
	{
		return UPackageTools::ReloadPackages(PackagesToReload, OutErrorMessage, EReloadPackagesInteractionMode::AssumePositive);
	}
};

// ---------------------------------------------------------------------------
// EditorCategoryUtils (FEditorCategoryUtils)
// ---------------------------------------------------------------------------
class FEditorCategoryUtilsProviderImpl final : public IEditorCategoryUtilsProvider
{
public:
	virtual FString GetCategoryDisplayString(const FString& UnsanitizedCategory) override { return FEditorCategoryUtils::GetCategoryDisplayString(UnsanitizedCategory); }
	virtual bool IsCategoryHiddenFromClass(const UStruct* Class, const FString& Category) override { return FEditorCategoryUtils::IsCategoryHiddenFromClass(Class, Category); }
};

// ---------------------------------------------------------------------------
// ActorFolders (FActorFolders singleton)
// ---------------------------------------------------------------------------
class FEditorActorFoldersProviderImpl final : public IEditorActorFoldersProvider
{
public:
	virtual void DeleteFolder(UWorld& InWorld, const FFolder& InFolderToDelete) override { FActorFolders::Get().DeleteFolder(InWorld, InFolderToDelete); }
	virtual bool IsInitializedForWorld(UWorld& InWorld) const override { return FActorFolders::Get().IsInitializedForWorld(InWorld); }
	virtual bool RenameFolderInWorld(UWorld& InWorld, const FFolder& OldPath, const FFolder& NewPath) override { return FActorFolders::Get().RenameFolderInWorld(InWorld, OldPath, NewPath); }
};

// ---------------------------------------------------------------------------
// ActorEditorContext (UActorEditorContextSubsystem singleton)
// ---------------------------------------------------------------------------
class FEditorActorEditorContextProviderImpl final : public IEditorActorEditorContextProvider
{
public:
	virtual void InitializeContextFromActor(AActor* Actor) override
	{
		if (UActorEditorContextSubsystem* Sub = UActorEditorContextSubsystem::Get())
		{
			Sub->InitializeContextFromActor(Actor);
		}
	}
	virtual void PopContext() override
	{
		if (UActorEditorContextSubsystem* Sub = UActorEditorContextSubsystem::Get())
		{
			Sub->PopContext();
		}
	}
	virtual void PushContext(bool bDuplicateContext) override
	{
		if (UActorEditorContextSubsystem* Sub = UActorEditorContextSubsystem::Get())
		{
			Sub->PushContext(bDuplicateContext);
		}
	}
};

// ---------------------------------------------------------------------------
// AnimationEditorUtils
// ---------------------------------------------------------------------------
class FEditorAnimationEditorUtilsProviderImpl final : public IEditorAnimationEditorUtilsProvider
{
public:
	virtual void BroadcastPoseWatchesChanged(UAnimBlueprint* AnimBlueprint, UEdGraphNode* Node) override { AnimationEditorUtils::OnPoseWatchesChanged().Broadcast(AnimBlueprint, Node); }
	virtual void RemovePoseWatch(UPoseWatch* PoseWatch, UAnimBlueprint* AnimBlueprintIfKnown) override { AnimationEditorUtils::RemovePoseWatch(PoseWatch, AnimBlueprintIfKnown); }
	virtual void SetupDebugLinkedAnimInstances(UAnimBlueprint* InAnimBlueprint, UObject* InRootObjectBeingDebugged) override { AnimationEditorUtils::SetupDebugLinkedAnimInstances(InAnimBlueprint, InRootObjectBeingDebugged); }
};

// ---------------------------------------------------------------------------
// DataTableEditorUtils (FDataTableEditorUtils; enum erased to int)
// ---------------------------------------------------------------------------
class FEditorDataTableEditorUtilsProviderImpl final : public IEditorDataTableEditorUtilsProvider
{
public:
	virtual void BroadcastPostChange(UDataTable* DataTable, int32 ChangeInfo) override { FDataTableEditorUtils::BroadcastPostChange(DataTable, static_cast<FDataTableEditorUtils::EDataTableChangeInfo>(ChangeInfo)); }
	virtual void BroadcastPreChange(UDataTable* DataTable, int32 ChangeInfo) override { FDataTableEditorUtils::BroadcastPreChange(DataTable, static_cast<FDataTableEditorUtils::EDataTableChangeInfo>(ChangeInfo)); }
};

// ---------------------------------------------------------------------------
// CurveTableEditorUtils (FCurveTableEditorUtils; enum erased to int)
// ---------------------------------------------------------------------------
class FEditorCurveTableEditorUtilsProviderImpl final : public IEditorCurveTableEditorUtilsProvider
{
public:
	virtual void BroadcastPostChange(UCurveTable* DataTable, int32 ChangeInfo) override { FCurveTableEditorUtils::BroadcastPostChange(DataTable, static_cast<FCurveTableEditorUtils::ECurveTableChangeInfo>(ChangeInfo)); }
	virtual void BroadcastPreChange(UCurveTable* DataTable, int32 ChangeInfo) override { FCurveTableEditorUtils::BroadcastPreChange(DataTable, static_cast<FCurveTableEditorUtils::ECurveTableChangeInfo>(ChangeInfo)); }
};

// ---------------------------------------------------------------------------
// EditorDirectories (FEditorDirectories singleton; enum erased to int)
// ---------------------------------------------------------------------------
class FEditorDirectoriesProviderImpl final : public IEditorDirectoriesProvider
{
public:
	virtual void SetLastDirectory(int32 InLastDir, const FString& InLastStr) override { FEditorDirectories::Get().SetLastDirectory(static_cast<ELastDirectory::Type>(InLastDir), InLastStr); }
	virtual FString GetLastDirectory(int32 InLastDir) const override { return FEditorDirectories::Get().GetLastDirectory(static_cast<ELastDirectory::Type>(InLastDir)); }
};

// ---------------------------------------------------------------------------
// EditorConfig (UnrealEd-owned settings UCLASS scalar accessors)
// ---------------------------------------------------------------------------
class FEditorConfigProviderImpl final : public IEditorConfigProvider
{
public:
	// --- UHierarchicalLODSettings ---
	virtual bool GetHLODSettingsSaveLODActorsToHLODPackages() const override
	{
		return GetDefault<UHierarchicalLODSettings>()->bSaveLODActorsToHLODPackages;
	}

	virtual UHierarchicalLODSetup* GetHLODSettingsForcedDefaultSetup(bool bLoadSynchronous) const override
	{
		const UHierarchicalLODSettings* HLODSettings = GetDefault<UHierarchicalLODSettings>();
		if (!HLODSettings->bForceSettingsInAllMaps)
		{
			return nullptr;
		}
		const bool bAvailable = bLoadSynchronous ? (HLODSettings->DefaultSetup.LoadSynchronous() != nullptr) : HLODSettings->DefaultSetup.IsLoaded();
		if (!bAvailable)
		{
			return nullptr;
		}
		return HLODSettings->DefaultSetup->GetDefaultObject<UHierarchicalLODSetup>();
	}

	virtual UMaterialInterface* GetHLODSettingsBaseMaterial() const override
	{
		return GetDefault<UHierarchicalLODSettings>()->BaseMaterial.LoadSynchronous();
	}

	virtual bool IsHLODSettingsValidFlattenMaterial(const UMaterialInterface* InBaseMaterial, bool bShowToaster) const override
	{
		return UHierarchicalLODSettings::IsValidFlattenMaterial(InBaseMaterial, bShowToaster);
	}

	// --- ULevelEditorPlaySettings (CDO) ---
	virtual bool GetLevelEditorPlaySettingsRouteGamepadToSecondWindow() const override
	{
		bool bValue = false;
		return GetDefault<ULevelEditorPlaySettings>()->GetRouteGamepadToSecondWindow(bValue) && bValue;
	}

	virtual bool GetLevelEditorPlaySettingsRunUnderOneProcess() const override
	{
		bool bValue = false;
		return GetDefault<ULevelEditorPlaySettings>()->GetRunUnderOneProcess(bValue) && bValue;
	}

	virtual bool GetLevelEditorPlaySettingsPlayNetMode(int32& OutNetMode) const override
	{
		EPlayNetMode NetMode = PIE_Standalone;
		const bool bResult = GetDefault<ULevelEditorPlaySettings>()->GetPlayNetMode(NetMode);
		OutNetMode = static_cast<int32>(NetMode);
		return bResult;
	}

	virtual bool GetLevelEditorPlaySettingsUseMouseForTouch() const override
	{
		return GetDefault<ULevelEditorPlaySettings>()->UseMouseForTouch;
	}

	virtual int32 GetLevelEditorPlaySettingsPlayInEditorSoundQualityLevel() const override
	{
		return GetDefault<ULevelEditorPlaySettings>()->PlayInEditorSoundQualityLevel;
	}

	virtual FString GetLevelEditorPlaySettingsDeviceToEmulate() const override
	{
		return GetDefault<ULevelEditorPlaySettings>()->DeviceToEmulate;
	}

	virtual void GetLevelEditorPlaySettingsCustomUnsafeZones(float ScreenWidth, float ScreenHeight, TArray<FVector2D>& OutStarts, TArray<FVector2D>& OutDimensions) const override
	{
		ULevelEditorPlaySettings* PlaySettings = GetMutableDefault<ULevelEditorPlaySettings>();
		PlaySettings->CalculateCustomUnsafeZones(PlaySettings->CustomUnsafeZoneStarts, PlaySettings->CustomUnsafeZoneDimensions, PlaySettings->DeviceToEmulate, FVector2D(ScreenWidth, ScreenHeight));
		OutStarts = PlaySettings->CustomUnsafeZoneStarts;
		OutDimensions = PlaySettings->CustomUnsafeZoneDimensions;
	}

	// --- ULevelEditorPlaySettings (instance, type-erased) ---
	virtual bool GetLevelEditorPlaySettingsServerPort(const UObject* PlaySettings, uint16& OutServerPort) const override
	{
		OutServerPort = 0;
		const ULevelEditorPlaySettings* Settings = Cast<ULevelEditorPlaySettings>(PlaySettings);
		return Settings && Settings->GetServerPort(OutServerPort);
	}

	virtual FString GetLevelEditorPlaySettingsNetworkEmulationURLOptions(const UObject* PlaySettings, bool bTargetIsServer) const override
	{
		const ULevelEditorPlaySettings* Settings = Cast<ULevelEditorPlaySettings>(PlaySettings);
		if (!Settings || !Settings->IsNetworkEmulationEnabled())
		{
			return FString();
		}
		const NetworkEmulationTarget Target = bTargetIsServer ? NetworkEmulationTarget::Server : NetworkEmulationTarget::Client;
		if (!Settings->NetworkEmulationSettings.IsEmulationEnabledForTarget(Target))
		{
			return FString();
		}
		return Settings->NetworkEmulationSettings.BuildPacketSettingsForURL();
	}

	// --- ULevelEditorViewportSettings ---
	virtual float GetLevelEditorViewportSettingsSplineLineThicknessAdjustment() const override
	{
		return GetDefault<ULevelEditorViewportSettings>()->SplineLineThicknessAdjustment;
	}

	virtual void RegisterLevelEditorViewportSettingsSplineThicknessChangeHook(TFunction<void()> OnChanged) const override
	{
		GetMutableDefault<ULevelEditorViewportSettings>()->OnSettingChanged().AddLambda([OnChanged = MoveTemp(OnChanged)](FName PropertyName)
		{
			if (PropertyName == GET_MEMBER_NAME_CHECKED(ULevelEditorViewportSettings, SplineLineThicknessAdjustment) || PropertyName.IsNone())
			{
				OnChanged();
			}
		});
	}

	// --- ULevelEditorMiscSettings ---
	virtual bool GetLevelEditorMiscSettingsCreateNewAudioDeviceForPlayInEditor() const override
	{
		return GetDefault<ULevelEditorMiscSettings>()->bCreateNewAudioDeviceForPlayInEditor;
	}

	virtual bool GetLevelEditorMiscSettingsPromptWhenAddingToLevelOutsideBounds() const override
	{
		return GetDefault<ULevelEditorMiscSettings>()->bPromptWhenAddingToLevelOutsideBounds;
	}

	virtual bool GetLevelEditorMiscSettingsPromptWhenAddingToLevelBeforeCheckout() const override
	{
		return GetDefault<ULevelEditorMiscSettings>()->bPromptWhenAddingToLevelBeforeCheckout;
	}

	virtual uint32 GetLevelEditorMiscSettingsAvoidRelabelOnPasteSelected() const override
	{
		return GetMutableDefault<ULevelEditorMiscSettings>()->bAvoidRelabelOnPasteSelected;
	}

	virtual void SetLevelEditorMiscSettingsAvoidRelabelOnPasteSelected(uint32 InValue) const override
	{
		GetMutableDefault<ULevelEditorMiscSettings>()->bAvoidRelabelOnPasteSelected = InValue;
	}

	// --- UEditorPerProjectUserSettings ---
	virtual FString GetEditorPerProjectUserSettingsDataSourceFolder() const override
	{
		return GetDefault<UEditorPerProjectUserSettings>()->DataSourceFolder.Path;
	}

	// --- UAnimBlueprintSettings ---
	virtual bool GetAnimBlueprintSettingsAllowEventGraphs() const override { return GetDefault<UAnimBlueprintSettings>()->bAllowEventGraphs; }
	virtual bool GetAnimBlueprintSettingsAllowDelegates() const override { return GetDefault<UAnimBlueprintSettings>()->bAllowDelegates; }
	virtual bool GetAnimBlueprintSettingsAllowMacros() const override { return GetDefault<UAnimBlueprintSettings>()->bAllowMacros; }
	virtual bool GetAnimBlueprintSettingsSupportInputEventsForBackwardsCompatibility() const override { return GetDefault<UAnimBlueprintSettings>()->bSupportInputEventsForBackwardsCompatibility; }
	virtual bool GetAnimBlueprintSettingsRestrictBaseFunctionOverrides() const override { return GetDefault<UAnimBlueprintSettings>()->bRestrictBaseFunctionOverrides; }
	virtual bool GetAnimBlueprintSettingsBaseFunctionOverrideAllowListContains(FName InFunctionName) const override { return GetDefault<UAnimBlueprintSettings>()->BaseFunctionOverrideAllowList.Contains(InFunctionName); }
	virtual bool GetAnimBlueprintSettingsAllowAnimBlueprints() const override { return GetDefault<UAnimBlueprintSettings>()->bAllowAnimBlueprints; }

	// --- UEditorStyleSettings ---
	virtual uint32 GetEditorStyleSettingsGridSnapSize() const override
	{
		return GetDefault<UEditorStyleSettings>()->GridSnapSize;
	}

	// --- UEditorLoadingSavingSettings ---
	virtual bool GetEditorLoadingSavingSettingsDirtyMigratedBlueprints() const override
	{
		return GetDefault<UEditorLoadingSavingSettings>()->bDirtyMigratedBlueprints;
	}
};

// ---------------------------------------------------------------------------
// StaticLighting (FStaticLightingDescriptors UNREALED_API methods + lightmap sample global)
// ---------------------------------------------------------------------------

class FEditorStaticLightingProviderImpl final : public IEditorStaticLightingProvider
{
public:
	virtual FStaticLightingDescriptors* GetDescriptors() override { return FStaticLightingDescriptors::Get(); }
	virtual void SetDescriptors(FStaticLightingDescriptors* InDescriptors) override { FStaticLightingDescriptors::Set(InDescriptors); }
	virtual void InitializeFromWorld(FStaticLightingDescriptors* Descriptors, UWorld* World) override { Descriptors->InitializeFromWorld(World); }
	virtual bool CreateAndUpdateActors(FStaticLightingDescriptors* Descriptors) override { return Descriptors->CreateAndUpdateActors(); }
	virtual UMapBuildDataRegistry* GetOrCreateRegistryForActor(FStaticLightingDescriptors* Descriptors, AActor* Actor) override { return Descriptors->GetOrCreateRegistryForActor(Actor); }
	virtual UMapBuildDataRegistry* GetRegistryForActor(FStaticLightingDescriptors* Descriptors, AActor* Actor, bool bCreateIfNotFound) override { return Descriptors->GetRegistryForActor(Actor, bCreateIfNotFound); }
	virtual TArray<UMapBuildDataRegistry*> GetAllMapBuildData(FStaticLightingDescriptors* Descriptors) override { return Descriptors->GetAllMapBuildData(); }
	virtual FSelectedLightmapSample* GetCurrentSelectedLightmapSample() override { return &::GCurrentSelectedLightmapSample; }

	// --- Lightmass static-lighting export (operate on the passed-in mapping/mesh + exporter) ---
	virtual void ExportBSPSurfaceMapping(FBSPSurfaceStaticLighting* Mapping, FLightmassExporter* Exporter) override
	{
		const UModel* Model = Mapping->GetModel();
		if (!Model) { return; }

		Exporter->BSPSurfaceMappings.AddUnique(Mapping);

		// remember all the models used by all the BSP mappings
		Exporter->Models.AddUnique(Model);

		const FNodeGroup* NodeGroup = Mapping->NodeGroup;

		// get all the materials used in the node group
		for (int32 NodeIndex = 0; NodeIndex < NodeGroup->Nodes.Num(); NodeIndex++)
		{
			const FBspSurf& Surf = Model->Surfs[Model->Nodes[NodeGroup->Nodes[NodeIndex]].iSurf];

			UMaterialInterface* Material = Surf.Material;
			if (Material)
			{
				Exporter->AddMaterial(Material);
			}
		}

		for (int32 LightIdx = 0; LightIdx < NodeGroup->RelevantLights.Num(); LightIdx++)
		{
			ULightComponent* Light = NodeGroup->RelevantLights[LightIdx];
			if (Light)
			{
				Exporter->AddLight(Light);
			}
		}
	}

	virtual void ExportStaticMeshMeshInstance(const FStaticMeshStaticLightingMesh* Mesh, FLightmassExporter* Exporter) override
	{
		Exporter->StaticMeshLightingMeshes.AddUnique(Mesh);

		for (int32 LightIdx = 0; LightIdx < Mesh->RelevantLights.Num(); LightIdx++)
		{
			ULightComponent* Light = Mesh->RelevantLights[LightIdx];
			if (Light)
			{
				Exporter->AddLight(Light);
			}
		}

		const UStaticMesh* StaticMesh = Mesh->GetStaticMesh();
		const UStaticMeshComponent* Primitive = Mesh->GetPrimitive();

		// Add the UStaticMesh and materials to the exporter...
		if (StaticMesh && StaticMesh->GetRenderData())
		{
			Exporter->StaticMeshes.AddUnique(StaticMesh);
			if (Primitive)
			{
				for (int32 ResourceIndex = 0; ResourceIndex < StaticMesh->GetRenderData()->LODResources.Num(); ++ResourceIndex)
				{
					const FStaticMeshLODResources& LODResourceData = StaticMesh->GetRenderData()->LODResources[ResourceIndex];
					for (int32 SectionIndex = 0; SectionIndex < LODResourceData.Sections.Num(); ++SectionIndex)
					{
						const FStaticMeshSection& Section = LODResourceData.Sections[SectionIndex];
						UMaterialInterface* Material = Primitive->GetMaterial(Section.MaterialIndex);
						Exporter->AddMaterial(Material);
					}
				}
			}
		}
	}

	virtual void ExportStaticMeshMapping(FStaticMeshStaticLightingTextureMapping* Mapping, FLightmassExporter* Exporter) override
	{
		Exporter->StaticMeshTextureMappings.AddUnique(Mapping);
	}

	virtual void ExportGlobalVolumeMapping(FStaticLightingGlobalVolumeMapping* Mapping, FLightmassExporter* Exporter) override
	{
		Exporter->VolumeMappings.AddUnique(Mapping);
	}

	virtual bool DebugStaticLightingTextureMapping(const FStaticLightingTextureMapping* Mapping) override
	{
		// This only works for mappings that have a one to one relationship with the associated component.
		// Other mapping types need to override this function.
		const bool bDebug = ::GCurrentSelectedLightmapSample.Component
			&& ::GCurrentSelectedLightmapSample.Component == Mapping->Mesh->Component
			// Only allow debugging if the lightmap resolution hasn't changed
			&& ::GCurrentSelectedLightmapSample.MappingSizeX == Mapping->SizeX
			&& ::GCurrentSelectedLightmapSample.MappingSizeY == Mapping->SizeY;
		return bDebug;
	}
};

// ---------------------------------------------------------------------------
// AssetFactory (UCSVImportFactory + UBlueprintFactory)
// ---------------------------------------------------------------------------
class FEditorAssetFactoryProviderImpl final : public IEditorAssetFactoryProvider
{
public:
	virtual UObject* ImportDataTableText(UDataTable* DataTable, const FString& InString, UScriptStruct* ImportRowStruct, bool bAsJson) override
	{
		UCSVImportFactory* ImportFactory = NewObject<UCSVImportFactory>();
		ImportFactory->AutomatedImportSettings.bForceAutomatedImport = ImportRowStruct != nullptr;
		ImportFactory->AutomatedImportSettings.ImportRowStruct = ImportRowStruct;

		bool bWasCancelled = false;
		const TCHAR* Buffer = *InString;
		return ImportFactory->FactoryCreateText(
			DataTable->GetClass(),
			DataTable->GetOuter(),
			DataTable->GetFName(),
			DataTable->GetFlags(),
			nullptr,
			bAsJson ? TEXT("json") : TEXT("csv"),
			Buffer,
			Buffer + InString.Len(),
			nullptr,
			bWasCancelled);
	}

	virtual bool ReimportDataTableCSV(UDataTable* DataTable, UScriptStruct* ImportRowStruct) override
	{
		UCSVImportFactory* ImportFactory = NewObject<UCSVImportFactory>();
		ImportFactory->AutomatedImportSettings.bForceAutomatedImport = ImportRowStruct != nullptr;
		ImportFactory->AutomatedImportSettings.ImportRowStruct = ImportRowStruct;
		return ImportFactory->ReimportCSV(DataTable) == EReimportResult::Succeeded;
	}

	virtual UObject* CreateBlueprintAssetWithFactory(UClass* ParentClass, const FString& AssetName, const FString& PackageDir, FName CallingContext) override
	{
		UBlueprintFactory* BlueprintFactory = NewObject<UBlueprintFactory>();
		BlueprintFactory->ParentClass = ParentClass;
		BlueprintFactory->bSkipClassPicker = true;

		UE::Editor::Assets::OnConfigureNewAsset.Broadcast(BlueprintFactory);
		if (BlueprintFactory->ConfigureProperties())
		{
			FEditorDirectories::Get().SetLastDirectory(ELastDirectory::NEW_ASSET, PackageDir);
			IAssetTools& AssetTools = FAssetToolsModule::GetModule().Get();
			return AssetTools.CreateAsset(AssetName, PackageDir, UBlueprint::StaticClass(), BlueprintFactory, CallingContext);
		}
		return nullptr;
	}
};

// ---------------------------------------------------------------------------
// Misc (assorted single editor operations)
// ---------------------------------------------------------------------------
class FEditorMiscProviderImpl final : public IEditorMiscProvider
{
public:
	virtual UActorFolder* GetActorFolder(const FFolder& InFolder, UWorld* InWorld, bool bAllowCreate) override
	{
		return FWorldPersistentFolders::GetActorFolder(InFolder, InWorld, bAllowCreate);
	}

	virtual void RemoveInvalidStructureMemberVariableFromBlueprint(UBlueprint* Blueprint) override
	{
		GetBlueprintGraphBridge().RemoveInvalidStructureMemberVariableFromBlueprint(Blueprint);
	}

	virtual void BuildAssetList(UObject* Object, const TArray<UClass*>& IgnoreClasses, const TArray<UPackage*>& IgnorePackages, TSet<UObject*>& OutReferencedAssets, bool bIncludeDefaultRefs, bool bOnlyDirectReferences) override
	{
		FFindReferencedAssets::BuildAssetList(Object, IgnoreClasses, IgnorePackages, OutReferencedAssets, bIncludeDefaultRefs, bOnlyDirectReferences);
	}

	virtual bool BuildHLODsWithFilters(UWorld* InWorld, const TArray<TSharedPtr<IHLODCreationFilter>>& InFilters) override
	{
		return UWorldPartitionHLODsBuilder::BuildWithFilters(InWorld, InFilters);
	}

	virtual UPackage* LoadWorldPackageForEditor(const FString& InLongPackageName, int32 InWorldType, uint32 InLoadFlags) override
	{
		return ::LoadWorldPackageForEditor(InLongPackageName, static_cast<EWorldType::Type>(InWorldType), InLoadFlags);
	}

	virtual bool IsUniqueObjectName(const FName& InName, UObject* Outer) override
	{
		return ::IsUniqueObjectName(InName, Outer);
	}

	virtual int32 ShowSuppressableWarningDialog(const FText& Message, const FText& Title, const FString& IniSettingName, const FText& ConfirmText, const FText& CancelText) override
	{
		FSuppressableWarningDialog::FSetupInfo Info(Message, Title, IniSettingName);
		Info.ConfirmText = ConfirmText;
		Info.CancelText = CancelText;
		FSuppressableWarningDialog WarningDialog(Info);
		return static_cast<int32>(WarningDialog.ShowModal());
	}

	virtual bool IsInPIE() override { return FPlayWorldCommandCallbacks::IsInPIE(); }

	virtual bool IsPreviewMaterial(const UMaterialInterface* InMaterial) override
	{
		return InMaterial && InMaterial->IsA(UPreviewMaterial::StaticClass());
	}

	virtual bool IsDebugSkelMeshComponent(const USceneComponent* InComponent) override
	{
		return InComponent && InComponent->IsA<UDebugSkelMeshComponent>();
	}

	virtual bool GraphContainsSetSkeletalMeshAssetNode(const UEdGraph* Graph) override
	{
		// Registered by BlueprintGraph at DLL static-init.
		check(UE::Editor::GGraphContainsSetSkeletalMeshAssetNodeFn);
		return UE::Editor::GGraphContainsSetSkeletalMeshAssetNodeFn(const_cast<UEdGraph*>(Graph));
	}

	virtual FHierarchicalLODBuilder* CreateHierarchicalLODBuilder(UWorld* InWorld) override
	{
		return new FHierarchicalLODBuilder(InWorld);
	}

	virtual void DestroyHierarchicalLODBuilder(FHierarchicalLODBuilder* InBuilder) override
	{
		delete InBuilder;
	}

	virtual void DeselectActors(const TArray<AActor*>& InActors) override
	{
		FDeselectedActorsEvent DeselectedActorsEvent(InActors);
	}

	virtual UThumbnailInfo* CreateWorldThumbnailInfo(UObject* Outer) override
	{
		return NewObject<UWorldThumbnailInfo>(Outer, NAME_None, RF_Transactional);
	}

	virtual bool GetThumbnailInfoUserModifiedShape(const UObject* ThumbnailInfo) override
	{
		const USceneThumbnailInfoWithPrimitive* Info = Cast<USceneThumbnailInfoWithPrimitive>(ThumbnailInfo);
		if (!Info)
		{
			Info = USceneThumbnailInfoWithPrimitive::StaticClass()->GetDefaultObject<USceneThumbnailInfoWithPrimitive>();
		}
		return Info->bUserModifiedShape;
	}

	virtual void CompilerResultsLogWarning(FCompilerResultsLog& Log, const FString& Message) override
	{
		Log.Warning(*Message);
	}

	virtual void CompilerResultsLogNote(FCompilerResultsLog& Log, const FString& Message) override
	{
		Log.Note(*Message);
	}

	virtual TSharedPtr<INameValidatorInterface> CreateBlueprintNameValidator(const UBlueprint* InBlueprint, const FName& InOriginalName, const UStruct* InValidationScope) override
	{
		return GetBlueprintGraphBridge().CreateBlueprintNameValidator(InBlueprint, InOriginalName, InValidationScope);
	}

	virtual bool IsNameValidByValidator(const TSharedPtr<INameValidatorInterface>& Validator, const FName& Name) override
	{
		return Validator.IsValid() && Validator->IsValid(Name) == EValidatorResult::Ok;
	}

	virtual void* CreateScopedEditorWorld(const FString& InPackageName, const void* InIVS, int32 InWorldType) override
	{
		const UWorld::InitializationValues& IVS = *static_cast<const UWorld::InitializationValues*>(InIVS);
		return new FScopedEditorWorld(FStringView(InPackageName), IVS, static_cast<EWorldType::Type>(InWorldType));
	}

	virtual UWorld* GetScopedEditorWorld(void* InHandle) override
	{
		return static_cast<FScopedEditorWorld*>(InHandle)->GetWorld();
	}

	virtual void DestroyScopedEditorWorld(void* InHandle) override
	{
		delete static_cast<FScopedEditorWorld*>(InHandle);
	}

	virtual FString GetEditorLoadingSavingTextDiffToolPath() override
	{
		return GetDefault<UEditorLoadingSavingSettings>()->TextDiffToolPath.FilePath;
	}

	virtual bool PromptForImportDuringPlayInEditor(bool bIsAutomated) override
	{
		return UE::Editor::PromptForImportDuringPlayInEditor(bIsAutomated);
	}
};

class FEditorEngineProviderImpl final : public IEditorEngineProvider
{
public:
	virtual bool IsEditorEnginePresent() const override
	{
		return GEditor != nullptr;
	}

	virtual UWorld* CreatePIEWorldFromEntry(FWorldContext& WorldContext, UWorld* InWorld, FString& PlayWorldMapName) override
	{
		return GEditor ? GEditor->CreatePIEWorldFromEntry(WorldContext, InWorld, PlayWorldMapName) : nullptr;
	}

	virtual bool SpawnPlayFromHereStart(UWorld* World, AActor*& OutPlayerStartPIE) override
	{
		return GEditor ? GEditor->SpawnPlayFromHereStart(World, OutPlayerStartPIE) : false;
	}

	virtual void TiePlayWorldToEditorContext(FWorldContext& WorldContext) override
	{
		if (GEditor)
		{
			WorldContext.AddRef(static_cast<UWorld*&>(GEditor->PlayWorld));
		}
	}

	virtual FString GetUserEditedPlayWorldURL() const override
	{
		return GEditor ? GEditor->UserEditedPlayWorldURL : FString();
	}

	virtual FString BuildPlayWorldURL(const TCHAR* MapName, bool bSpectatorMode, const FString& AdditionalURLOptions) override
	{
		return GEditor ? GEditor->BuildPlayWorldURL(MapName, bSpectatorMode, AdditionalURLOptions) : FString();
	}

	virtual bool IsVRPreviewActive() const override
	{
		return GEditor ? GEditor->IsVRPreviewActive() : false;
	}

	virtual bool IsSimulatingInEditor() const override
	{
		return GEditor->bIsSimulatingInEditor;
	}

	virtual UWorld* GetEditorPlayWorld() const override
	{
		return ToRawPtr(GEditor->PlayWorld);
	}

	virtual bool IsPlayingSessionInEditor() const override
	{
		return GEditor->IsPlayingSessionInEditor();
	}

	virtual bool IsPlaySessionInProgress() const override
	{
		return GEditor->IsPlaySessionInProgress();
	}

	virtual bool IsSimulateInEditorInProgress() const override
	{
		return GEditor->IsSimulateInEditorInProgress();
	}

	virtual bool IsPlaySessionDestinationInProcess() const override
	{
		const TOptional<FRequestPlaySessionParams> PlaySessionRequest = GEditor->GetPlaySessionRequest();
		return !PlaySessionRequest.IsSet() || PlaySessionRequest->SessionDestination == EPlaySessionDestinationType::InProcess;
	}
};

// --- provider instances (file-scope statics, registered for the lifetime of UnrealEd) ---
// The 9 GEditor-dependent/mixed providers are bound via Set/Get in Register/Unregister below.
static FEditorWorldProviderImpl GWorldProviderImpl;
static FEditorSelectionProviderImpl GSelectionProviderImpl;
static FEditorTransactionProviderImpl GTransactionProviderImpl;
static FEditorViewportProviderImpl GViewportProviderImpl;
static FEditorPreviewPlatformProviderImpl GPreviewPlatformProviderImpl;
static FEditorAssetProviderImpl GAssetProviderImpl;
static FEditorSaveProviderImpl GSaveProviderImpl;
static FEditorMiscProviderImpl GMiscProviderImpl;
static FEditorEngineProviderImpl GEngineProviderImpl;

// --- always-non-null providers: bound to the directly-dereferenced ::GEditor*Provider globals
// by self-registering statics. The impl instance is defined first (constructed first), then the
// registrar takes its address on module load and clears it on module unload. The Kismet2-utils
// providers and the IBlueprintGraphBridge impl bind the same way from BlueprintGraph
// (Editor/BlueprintGraphEditorProviders.cpp) at that DLL's static-init. ---
static FEditorComponentUtilsProviderImpl GComponentUtilsProviderImpl;
static struct FEditorComponentUtilsProviderRegistrar
{
	FEditorComponentUtilsProviderRegistrar() { ::GEditorComponentUtilsProvider = &GComponentUtilsProviderImpl; }
	~FEditorComponentUtilsProviderRegistrar() { ::GEditorComponentUtilsProvider = nullptr; }
} GComponentUtilsProviderRegistrar_Instance;

static FEditorObjectToolsProviderImpl GObjectToolsProviderImpl;
static struct FEditorObjectToolsProviderRegistrar
{
	FEditorObjectToolsProviderRegistrar() { ::GEditorObjectToolsProvider = &GObjectToolsProviderImpl; }
	~FEditorObjectToolsProviderRegistrar() { ::GEditorObjectToolsProvider = nullptr; }
} GObjectToolsProviderRegistrar_Instance;

static FEditorLevelUtilsProviderImpl GLevelUtilsProviderImpl;
static struct FEditorLevelUtilsProviderRegistrar
{
	FEditorLevelUtilsProviderRegistrar() { ::GEditorLevelUtilsProvider = &GLevelUtilsProviderImpl; }
	~FEditorLevelUtilsProviderRegistrar() { ::GEditorLevelUtilsProvider = nullptr; }
} GLevelUtilsProviderRegistrar_Instance;

static FEditorPackageToolsProviderImpl GPackageToolsProviderImpl;
static struct FEditorPackageToolsProviderRegistrar
{
	FEditorPackageToolsProviderRegistrar() { ::GEditorPackageToolsProvider = &GPackageToolsProviderImpl; }
	~FEditorPackageToolsProviderRegistrar() { ::GEditorPackageToolsProvider = nullptr; }
} GPackageToolsProviderRegistrar_Instance;

static FEditorCategoryUtilsProviderImpl GCategoryUtilsProviderImpl;
static struct FEditorCategoryUtilsProviderRegistrar
{
	FEditorCategoryUtilsProviderRegistrar() { ::GEditorCategoryUtilsProvider = &GCategoryUtilsProviderImpl; }
	~FEditorCategoryUtilsProviderRegistrar() { ::GEditorCategoryUtilsProvider = nullptr; }
} GCategoryUtilsProviderRegistrar_Instance;

static FEditorActorFoldersProviderImpl GActorFoldersProviderImpl;
static struct FEditorActorFoldersProviderRegistrar
{
	FEditorActorFoldersProviderRegistrar() { ::GEditorActorFoldersProvider = &GActorFoldersProviderImpl; }
	~FEditorActorFoldersProviderRegistrar() { ::GEditorActorFoldersProvider = nullptr; }
} GActorFoldersProviderRegistrar_Instance;

static FEditorActorEditorContextProviderImpl GActorEditorContextProviderImpl;
static struct FEditorActorEditorContextProviderRegistrar
{
	FEditorActorEditorContextProviderRegistrar() { ::GEditorActorEditorContextProvider = &GActorEditorContextProviderImpl; }
	~FEditorActorEditorContextProviderRegistrar() { ::GEditorActorEditorContextProvider = nullptr; }
} GActorEditorContextProviderRegistrar_Instance;

static FEditorAnimationEditorUtilsProviderImpl GAnimationEditorUtilsProviderImpl;
static struct FEditorAnimationEditorUtilsProviderRegistrar
{
	FEditorAnimationEditorUtilsProviderRegistrar() { ::GEditorAnimationEditorUtilsProvider = &GAnimationEditorUtilsProviderImpl; }
	~FEditorAnimationEditorUtilsProviderRegistrar() { ::GEditorAnimationEditorUtilsProvider = nullptr; }
} GAnimationEditorUtilsProviderRegistrar_Instance;

static FEditorDataTableEditorUtilsProviderImpl GDataTableEditorUtilsProviderImpl;
static struct FEditorDataTableEditorUtilsProviderRegistrar
{
	FEditorDataTableEditorUtilsProviderRegistrar() { ::GEditorDataTableEditorUtilsProvider = &GDataTableEditorUtilsProviderImpl; }
	~FEditorDataTableEditorUtilsProviderRegistrar() { ::GEditorDataTableEditorUtilsProvider = nullptr; }
} GDataTableEditorUtilsProviderRegistrar_Instance;

static FEditorCurveTableEditorUtilsProviderImpl GCurveTableEditorUtilsProviderImpl;
static struct FEditorCurveTableEditorUtilsProviderRegistrar
{
	FEditorCurveTableEditorUtilsProviderRegistrar() { ::GEditorCurveTableEditorUtilsProvider = &GCurveTableEditorUtilsProviderImpl; }
	~FEditorCurveTableEditorUtilsProviderRegistrar() { ::GEditorCurveTableEditorUtilsProvider = nullptr; }
} GCurveTableEditorUtilsProviderRegistrar_Instance;

static FEditorDirectoriesProviderImpl GDirectoriesProviderImpl;
static struct FEditorDirectoriesProviderRegistrar
{
	FEditorDirectoriesProviderRegistrar() { ::GEditorDirectoriesProvider = &GDirectoriesProviderImpl; }
	~FEditorDirectoriesProviderRegistrar() { ::GEditorDirectoriesProvider = nullptr; }
} GDirectoriesProviderRegistrar_Instance;

static FEditorConfigProviderImpl GConfigProviderImpl;
static struct FEditorConfigProviderRegistrar
{
	FEditorConfigProviderRegistrar() { ::GEditorConfigProvider = &GConfigProviderImpl; }
	~FEditorConfigProviderRegistrar() { ::GEditorConfigProvider = nullptr; }
} GConfigProviderRegistrar_Instance;

static FEditorStaticLightingProviderImpl GStaticLightingProviderImpl;
static struct FEditorStaticLightingProviderRegistrar
{
	FEditorStaticLightingProviderRegistrar() { ::GEditorStaticLightingProvider = &GStaticLightingProviderImpl; }
	~FEditorStaticLightingProviderRegistrar() { ::GEditorStaticLightingProvider = nullptr; }
} GStaticLightingProviderRegistrar_Instance;

static FEditorAssetFactoryProviderImpl GAssetFactoryProviderImpl;
static struct FEditorAssetFactoryProviderRegistrar
{
	FEditorAssetFactoryProviderRegistrar() { ::GEditorAssetFactoryProvider = &GAssetFactoryProviderImpl; }
	~FEditorAssetFactoryProviderRegistrar() { ::GEditorAssetFactoryProvider = nullptr; }
} GAssetFactoryProviderRegistrar_Instance;

} // namespace UE::Editor::Private

// Defined in StaticLightingSystem/StaticLightingExport.cpp (UnrealEd-side impl of the Landscape-owned
// ILandscapeStaticLightingProvider). Registered here so its translation unit is anchored against dead-stripping.
extern void RegisterLandscapeStaticLightingProvider();
extern void UnregisterLandscapeStaticLightingProvider();

// Defined in Tools/EditorInteractionEditorContextImpl.cpp (UnrealEd-side impl of the EITF-owned
// IEditorInteractionEditorAccess). Registered here so its translation unit is anchored against dead-stripping.
extern void RegisterEditorInteractionEditorContext();
extern void UnregisterEditorInteractionEditorContext();

// Defined in Kismet2/UnrealEdSubobjectDataBridge.cpp (UnrealEd-side impl of the SubobjectDataInterface-owned
// ISubobjectDataBridge). Registered here so its translation unit is anchored against dead-stripping.
extern void RegisterUnrealEdSubobjectDataBridge();
extern void UnregisterUnrealEdSubobjectDataBridge();

void RegisterUnrealEdEditorProviders()
{
	using namespace UE::Editor::Private;
	RegisterLandscapeStaticLightingProvider();
	RegisterEditorInteractionEditorContext();
	RegisterUnrealEdSubobjectDataBridge();
	SetEditorWorldProvider(&GWorldProviderImpl);
	SetEditorSelectionProvider(&GSelectionProviderImpl);
	SetEditorTransactionProvider(&GTransactionProviderImpl);
	SetEditorViewportProvider(&GViewportProviderImpl);
	SetEditorPreviewPlatformProvider(&GPreviewPlatformProviderImpl);
	SetEditorAssetProvider(&GAssetProviderImpl);
	SetEditorSaveProvider(&GSaveProviderImpl);
	SetEditorMiscProvider(&GMiscProviderImpl);
	SetEditorEngineProvider(&GEngineProviderImpl);
	// The remaining providers are bound by self-registering statics (FEditor*ProviderRegistrar)
	// on module load; they are never registered/unregistered here.
}

void UnregisterUnrealEdEditorProviders()
{
	UnregisterLandscapeStaticLightingProvider();
	UnregisterEditorInteractionEditorContext();
	UnregisterUnrealEdSubobjectDataBridge();
	SetEditorWorldProvider(nullptr);
	SetEditorSelectionProvider(nullptr);
	SetEditorTransactionProvider(nullptr);
	SetEditorViewportProvider(nullptr);
	SetEditorPreviewPlatformProvider(nullptr);
	SetEditorAssetProvider(nullptr);
	SetEditorSaveProvider(nullptr);
	SetEditorMiscProvider(nullptr);
	SetEditorEngineProvider(nullptr);
}
