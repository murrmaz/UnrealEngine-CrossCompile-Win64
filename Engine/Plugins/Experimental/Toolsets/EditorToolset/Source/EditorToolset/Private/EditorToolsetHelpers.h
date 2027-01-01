// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"

#include "Dom/JsonValue.h"

class AActor;
class UActorComponent;
class UAsyncImportResult;
class UBlueprint;
class UClass;
class UInterchangeGenericAssetsPipeline;
class UObject;
struct FSubobjectDataHandle;

namespace UE::EditorToolset
{
	/**
	 * Raises UE::ToolsetRegistry::MakeUnsafeReadError and returns true while garbage collection holds the object hash lock,
	 * when a find is fatal even under FIsSavingPackageIgnoreScope. Call it before an FIsSavingPackageIgnoreScope.
	 */
	bool RefuseWhileObjectHashLocked(const FString& Subject, const TCHAR* Action);

	/**
	 * RefuseWhileObjectHashLocked, which also refuses during a package save while the asset registry has not gathered every
	 * asset: UEditorAssetSubsystem then waits for it or scans, which broadcasts asset events to listeners that find objects.
	 */
	bool RefuseWhileRegistryUnready(const FString& Subject, const TCHAR* Action);

	/**
	 * Raises and returns true for a template actor, such as a class default object, while a package is saving or garbage
	 * collection is running: gathering a Blueprint template's subobjects creates its missing component override templates.
	 * Actor may be null.
	 */
	bool RefuseWhileComponentsUnlistable(const AActor* Actor);

	/**
	 * Returns whether a write to Object is allowed. Object may be an actor, or an actor component
	 * (in which case its owning actor is checked).
	 *
	 * Raises if Object is null or destroyed, if the asset that owns it is read-only, or if Object
	 * (or its owning actor) sits inside a level instance that is not currently being edited.
	 */
	bool RequireEditable(UObject* Object);

	/**
	 * Compiles Blueprint, raising and returning false if it reports an error. The error lists the compiler's
	 * messages, which the compile does not otherwise surface, followed by Note when it is not empty.
	 */
	bool RequireBlueprintCompiles(UBlueprint* Blueprint, const FString& Note = FString());

	/**
	 * Brings the world transforms and bounds of Object's unregistered scene components up to date,
	 * without registering them. Object may be an actor (all of its components), or an actor component
	 * (that component, unless its owning actor is unregistered, in which case all of the actor's).
	 *
	 * Call it before any world-space read or write of a caller-supplied actor or component, such as one
	 * in a level that is loaded but not open. Registered components and templates are left alone.
	 * Components attached to a socket of an unregistered skinned mesh are not placed correctly.
	 */
	void ReconcileWorldTransform(UObject* Object);

	/**
	 * Returns the world-space box around Actor's primitive components, colliding or not, as
	 * AActor::GetActorBounds does. Unlike it, also correct for an actor whose components are not
	 * registered (see ReconcileWorldTransform), counting the components that registering would.
	 */
	FBox GetActorBounds(AActor* Actor);

	/**
	 * Actor's label, as AActor::GetActorLabel returns it. An actor without one, such as a class default object, is given its
	 * default label and the label change is broadcast; while a package is saving or garbage collection is running, whose
	 * listeners find objects, that label is returned without being stored or broadcast.
	 */
	FString GetActorLabel(const AActor& Actor);

	/**
	 * Raises and returns true for an asset still compiling asynchronously while a package is saving or garbage collection is
	 * running: reading it would finish its compilation, whose PostCompilation broadcasts property changes to listeners that
	 * find objects.
	 */
	bool RefuseWhileCompiling(const UObject* Asset);

	/**
	 * Updates the position, rotation, and/or scale of an actor.
	 *
	 * Raises if Actor is a blueprint actor with no root component.
	 */
	void SetActorTransform(AActor* Actor, const FTransform& Xform, bool bWorldSpace);

	/**
	 * Returns a human-readable text diff between two actors' canonical state.
	 *
	 * Raises if OldActor or NewActor is null.
	 */
	FString DiffActors(AActor* OldActor, AActor* NewActor);

	/**
	 * Adds a component of ComponentType named Name to Owner, which may be an actor instance, a
	 * Blueprint, or a SceneComponent (to attach as a child of that component).
	 *
	 * Raises if Owner is null, ComponentType is not an ActorComponent subclass, or the underlying
	 * subobject creation fails.
	 *
	 * If UndoDescription is not empty, the edit is recorded as one undo transaction with that title,
	 * opened once the arguments check out. Otherwise it records none of its own, so a caller can
	 * wrap it in a transaction.
	 */
	UActorComponent* AddComponent(
		UObject* Owner, UClass* ComponentType, const FString& Name, const FText& UndoDescription = FText::GetEmpty());

	/**
	 * Adds a new component subobject as a child of BaseHandle, renames it to Name, and returns the
	 * new component.
	 *
	 * Raises and returns nullptr if the SubobjectDataSubsystem reports a failure (e.g. Blueprint
	 * has no SimpleConstructionScript).
	 */
	UActorComponent* AddComponentSubobject(
		const FSubobjectDataHandle& BaseHandle, UClass* ComponentType, const FString& Name, UBlueprint* Blueprint);

	/**
	 * Returns a message saying why Scale cannot be used as the scale of a mesh import, or an empty string if it is
	 * unset or fine. Zero, negative and non-finite scales are refused, and so are scales too small for the import to
	 * honor, which it would silently replace with 1.
	 *
	 * Check this before importing, so that a call that fails does not leave an asset behind at the wrong size.
	 */
	FString GetImportUniformScaleError(const TOptional<float>& Scale);

	/**
	 * Imports a mesh file through Interchange with the pipelines an editor import of it uses (the
	 * project's default pipeline stack for its format), so the import differs from an editor
	 * import only in the options applied here.
	 *
	 * bImportMaterials and bImportTextures override the project's pipeline settings only when set.
	 * Textures import only if materials do, as the options are documented.
	 *
	 * Configure adjusts the stack's generic assets pipeline, where the mesh and animation options
	 * live, after bImportMaterials and bImportTextures are applied to it. When that pipeline places
	 * assets in subfolders, FolderPath/AssetName is not checked for conflicts, leaving them to
	 * Interchange as an editor import does.
	 *
	 * The result holds an error if SourceFile is not a mesh format Interchange imports, or if the
	 * stack has no generic assets pipeline to apply the options to.
	 */
	UAsyncImportResult* ImportMeshFile(
		const FString& FolderPath, const FString& AssetName, const FString& SourceFile,
		TOptional<bool> bImportMaterials, TOptional<bool> bImportTextures, bool bReplaceExisting, bool bSave, UClass* MeshClass,
		TFunctionRef<void(UInterchangeGenericAssetsPipeline& Pipeline)> Configure);
}
