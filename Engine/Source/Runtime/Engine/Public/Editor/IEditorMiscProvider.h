// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"
#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"

#if WITH_EDITOR

class UObject;
class UClass;
class UWorld;
class UPackage;
class UBlueprint;
class UActorFolder;
class UMaterialInterface;
class USceneComponent;
class UEdGraph;
class AActor;
class UThumbnailInfo;
class FText;
struct FFolder;
class FCompilerResultsLog;
struct IHLODCreationFilter;
struct FHierarchicalLODBuilder;
class UStruct;
class INameValidatorInterface;

/**
 * Catch-all editor-side utility operations callable from the runtime Engine module.
 *
 * Editor-only enums are type-erased to int32; type-identity checks are exposed as bool methods.
 */
class IEditorMiscProvider
{
public:
	virtual ~IEditorMiscProvider() = default;

	/** FWorldPersistentFolders::GetActorFolder(FFolder(RootObject,FolderPath), World, bAllowCreate). */
	virtual UActorFolder* GetActorFolder(const FFolder& InFolder, UWorld* InWorld, bool bAllowCreate) = 0;

	/** FStructureEditorUtils::RemoveInvalidStructureMemberVariableFromBlueprint(Blueprint). */
	virtual void RemoveInvalidStructureMemberVariableFromBlueprint(UBlueprint* Blueprint) = 0;

	/** FFindReferencedAssets::BuildAssetList(Object, IgnoreClasses, IgnorePackages, OutReferencedAssets, bIncludeDefaultRefs, bOnlyDirectReferences). */
	virtual void BuildAssetList(UObject* Object, const TArray<UClass*>& IgnoreClasses, const TArray<UPackage*>& IgnorePackages, TSet<UObject*>& OutReferencedAssets, bool bIncludeDefaultRefs, bool bOnlyDirectReferences) = 0;

	/** UWorldPartitionHLODsBuilder::BuildWithFilters(World, Filters). */
	virtual bool BuildHLODsWithFilters(UWorld* InWorld, const TArray<TSharedPtr<IHLODCreationFilter>>& InFilters) = 0;

	/** Global LoadWorldPackageForEditor(LongPackageName, InWorldType, InLoadFlags). InWorldType is EWorldType::Type (erased to int32). */
	virtual UPackage* LoadWorldPackageForEditor(const FString& InLongPackageName, int32 InWorldType, uint32 InLoadFlags) = 0;

	/** Global UnrealEd IsUniqueObjectName(InName, Outer). */
	virtual bool IsUniqueObjectName(const FName& InName, UObject* Outer) = 0;

	/**
	 * Shows a FSuppressableWarningDialog (modal) with the given message/title/ini-setting and
	 * Yes/No confirm/cancel text. Returns the FSuppressableWarningDialog::EResult erased to int32
	 * (Suppressed = -1, Cancel = 0, Confirm = 1).
	 */
	virtual int32 ShowSuppressableWarningDialog(const FText& Message, const FText& Title, const FString& IniSettingName, const FText& ConfirmText, const FText& CancelText) = 0;

	/** FPlayWorldCommandCallbacks::IsInPIE(). */
	virtual bool IsInPIE() = 0;

	/** Whether InMaterial IsA UPreviewMaterial (impl does the IsA). */
	virtual bool IsPreviewMaterial(const UMaterialInterface* InMaterial) = 0;

	/** Whether InComponent IsA UDebugSkelMeshComponent (impl does the IsA). */
	virtual bool IsDebugSkelMeshComponent(const USceneComponent* InComponent) = 0;

	/** UE::Private::GraphContainsSetSkeletalMeshAssetNode(Graph). */
	virtual bool GraphContainsSetSkeletalMeshAssetNode(const UEdGraph* Graph) = 0;

	/** Create hierarchical lod builder. */
	virtual FHierarchicalLODBuilder* CreateHierarchicalLODBuilder(UWorld* InWorld) = 0;

	/** Delete hierarchical lod builder. */
	virtual void DestroyHierarchicalLODBuilder(FHierarchicalLODBuilder* InBuilder) = 0;

	/** FDeselectedActorsEvent RAII broadcast: editor-deselects InActors (does the GEditor selection work). */
	virtual void DeselectActors(const TArray<AActor*>& InActors) = 0;

	/** NewObject<UWorldThumbnailInfo>(Outer, NAME_None, RF_Transactional). */
	virtual UThumbnailInfo* CreateWorldThumbnailInfo(UObject* Outer) = 0;

	/**
	 * FMaterialInterfaceBuildData::ShouldForcePlanePreview helper: reads bUserModifiedShape off the material's
	 * USceneThumbnailInfoWithPrimitive (or its CDO when ThumbnailInfo isn't that type).
	 */
	virtual bool GetThumbnailInfoUserModifiedShape(const UObject* ThumbnailInfo) = 0;

	/** Log.Warning(*Message) on a compiler results log (FCompilerResultsLog is UnrealEd-owned). */
	virtual void CompilerResultsLogWarning(FCompilerResultsLog& Log, const FString& Message) = 0;

	/** Log.Note(*Message) on a compiler results log (FCompilerResultsLog is UnrealEd-owned). */
	virtual void CompilerResultsLogNote(FCompilerResultsLog& Log, const FString& Message) = 0;

	/** MakeShareable(new FKismetNameValidator(InBlueprint, InOriginalName, InValidationScope)) (INameValidatorInterface/FKismetNameValidator are UnrealEd-owned). */
	virtual TSharedPtr<INameValidatorInterface> CreateBlueprintNameValidator(const UBlueprint* InBlueprint, const FName& InOriginalName, const UStruct* InValidationScope) = 0;

	/** Whether Name passes Validator (Validator->IsValid(Name) == EValidatorResult::Ok). Lets callers reuse one validator across a loop. */
	virtual bool IsNameValidByValidator(const TSharedPtr<INameValidatorInterface>& Validator, const FName& Name) = 0;

	/**
	 * new FScopedEditorWorld(FStringView(InPackageName), *(const UWorld::InitializationValues*)InIVS, EWorldType from int32),
	 * returned as an opaque handle. InIVS points at a fully-built UWorld::InitializationValues (type-erased to keep this
	 * header free of Engine/World.h). InWorldType is EWorldType::Type erased to int32.
	 */
	virtual void* CreateScopedEditorWorld(const FString& InPackageName, const void* InIVS, int32 InWorldType) = 0;

	/** ((FScopedEditorWorld*)InHandle)->GetWorld(). */
	virtual UWorld* GetScopedEditorWorld(void* InHandle) = 0;

	/** delete (FScopedEditorWorld*)InHandle. */
	virtual void DestroyScopedEditorWorld(void* InHandle) = 0;

	/** GetDefault<UEditorLoadingSavingSettings>()->TextDiffToolPath.FilePath. */
	virtual FString GetEditorLoadingSavingTextDiffToolPath() = 0;

	/** UE::Editor::PromptForImportDuringPlayInEditor(). Returns true when the import can proceed. */
	virtual bool PromptForImportDuringPlayInEditor(bool bIsAutomated) = 0;
};

ENGINE_API void SetEditorMiscProvider(IEditorMiscProvider* InProvider);
ENGINE_API IEditorMiscProvider* GetEditorMiscProvider();

namespace UE::Editor
{
	/**
	 * UE::Private::GraphContainsSetSkeletalMeshAssetNode, registered by BlueprintGraph at DLL static-init
	 * so the misc provider impl can forward to it without linking BlueprintGraph.
	 */
	extern ENGINE_API bool (*GGraphContainsSetSkeletalMeshAssetNodeFn)(UEdGraph* Graph);
}

#endif // WITH_EDITOR
