// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ActorToolset.h"

#include "ActorEditorUtils.h"
#include "BlueprintEditorLibrary.h"
#include "Components/ActorComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Components/SceneComponent.h"
#include "Dom/JsonValue.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EditorToolsetHelpers.h"
#include "Engine/Blueprint.h"
#include "Engine/EngineTypes.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Kismet/KismetMathLibrary.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_Variable.h"
#include "Kismet/KismetSystemLibrary.h"
#include "PhysicsEngine/PhysicsObjectExternalInterface.h"
#include "ScopedTransaction.h"
#include "SubobjectData.h"
#include "SubobjectDataBlueprintFunctionLibrary.h"
#include "SubobjectDataHandle.h"
#include "SubobjectDataSubsystem.h"
#include "ToolsetRegistry/AssetHelpers.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "ActorToolset"

namespace
{
	ETeleportType TeleportType(bool bTeleport)
	{
		return bTeleport ? ETeleportType::TeleportPhysics : ETeleportType::None;
	}

	TArray<UActorComponent*> RemoveEditorOnlyComponents(TArray<UActorComponent*> Components)
	{
		// Besides components flagged editor-only, the cooker drops those of editor-only classes or outers.
		Components.RemoveAll([](const UActorComponent* Component)
		{
			return IsEditorOnlyObject(Component);
		});
		return Components;
	}

	// Modify() only records a transactional object, and a Blueprint's CDO isn't one until it is flagged.
	void ModifyForUndo(AActor* Actor)
	{
		if (Actor->HasAnyFlags(RF_ClassDefaultObject))
		{
			Actor->SetFlags(RF_Transactional);
		}
		Actor->Modify();
	}

	// The actor's own Lock Actor Movement setting, apart from anything else that locks it. IsLockLocation is the
	// answer that matters, so this is for restoring the setting.
	bool GetLockFlag(const AActor* Actor)
	{
		const FBoolProperty* Property =
			CastField<FBoolProperty>(AActor::StaticClass()->FindPropertyByName(TEXT("bLockLocation")));
		return Property && Property->GetPropertyValue_InContainer(Actor);
	}

	// Raises and returns false if the editor prevents Actor from being moved. The check is the editor's own.
	bool RequireMovable(const AActor* Actor)
	{
		if (!Actor->IsLockLocation())
		{
			return true;
		}
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Actor \"%s\" is locked against movement. Unlock it in the editor before changing its transform."),
			*Actor->GetActorLabel()));
		return false;
	}
}

FString UActorToolset::GetLabel(AActor* Actor)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return FString();
	}
	return UE::EditorToolset::GetActorLabel(*Actor);
}

void UActorToolset::SetLabel(AActor* Actor, const FString& Label)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Actor))
	{
		return;
	}
	// SetActorLabel trims the label and silently refuses an invalid one, which would leave an empty undo
	// entry, so do both here first.
	const FString NewLabel = Label.TrimStartAndEnd();
	FText InvalidReason;
	if (!FActorEditorUtils::ValidateActorName(FText::FromString(NewLabel), InvalidReason))
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Invalid actor label \"%s\": %s"), *NewLabel, *InvalidReason.ToString()));
		return;
	}
	// Compare as SetActorLabel does: case-sensitively, and without generating a default label, which would
	// change the actor outside the transaction.
	if (Actor->GetActorLabel(false).Equals(NewLabel, ESearchCase::CaseSensitive))
	{
		return;
	}
	const FScopedTransaction Transaction(LOCTEXT("SetLabel", "Set Actor Label"));
	ModifyForUndo(Actor);
	Actor->SetActorLabel(NewLabel);
	if (!Actor->GetActorLabel(false).Equals(NewLabel, ESearchCase::CaseSensitive))
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Failed to set the label of %s to \"%s\"."), *Actor->GetName(), *NewLabel));
	}
}

TArray<FString> UActorToolset::GetTags(AActor* Actor)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return {};
	}
	TArray<FString> Result;
	Result.Reserve(Actor->Tags.Num());
	for (const FName& Tag : Actor->Tags)
	{
		Result.Add(Tag.ToString());
	}
	return Result;
}

bool UActorToolset::HasTag(AActor* Actor, const FString& Tag)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return false;
	}
	// Look in Tags directly: ActorHasTag always answers false for NAME_None, so it would hide a None tag that GetTags lists.
	return Actor->Tags.Contains(FName(*Tag));
}

void UActorToolset::AddTag(AActor* Actor, const FString& Tag)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Actor))
	{
		return;
	}
	const FName TagName(*Tag);
	// An empty string and "None" both convert to NAME_None, which no tag query can match, so a tag added that way
	// could never be found or removed again by name.
	if (TagName.IsNone())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("\"%s\" is not a valid tag: a tag cannot be empty or \"None\"."), *Tag));
		return;
	}
	if (Actor->Tags.Contains(TagName))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Actor \"%s\" already has tag \"%s\"."), *Actor->GetActorLabel(), *Tag));
		return;
	}
	const FScopedTransaction Transaction(LOCTEXT("AddTag", "Add Actor Tag"));
	ModifyForUndo(Actor);
	Actor->Tags.Add(TagName);
}

void UActorToolset::RemoveTag(AActor* Actor, const FString& Tag)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Actor))
	{
		return;
	}
	const FName TagName(*Tag);
	// Check Tags directly, not ActorHasTag, so a None tag that is already on the actor can be removed.
	if (!Actor->Tags.Contains(TagName))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Actor \"%s\" does not have tag \"%s\"."), *Actor->GetActorLabel(), *Tag));
		return;
	}
	const FScopedTransaction Transaction(LOCTEXT("RemoveTag", "Remove Actor Tag"));
	ModifyForUndo(Actor);
	// Removes every entry with this name, so it clears any duplicate None tags in one call.
	Actor->Tags.Remove(TagName);
}

FTransform UActorToolset::GetActorTransform(AActor* Actor)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return FTransform();
	}
	if (UBlueprintEditorLibrary::GetBlueprintAsset(Actor->GetOuter()))
	{
		USceneComponent* Root = GetRootComponent(Actor);
		return Root ? Root->GetRelativeTransform() : FTransform();
	}
	UE::EditorToolset::ReconcileWorldTransform(Actor);
	return Actor->GetActorTransform();
}

namespace
{
	// Returns Current with whichever of Translation, Rotation and Scale are set replacing its parts.
	FTransform WithOverrides(
		const FTransform& Current, const TOptional<FVector>& Translation, const TOptional<FRotator>& Rotation,
		const TOptional<FVector>& Scale)
	{
		FTransform Result = Current;
		if (Translation.IsSet())
		{
			Result.SetTranslation(Translation.GetValue());
		}
		if (Rotation.IsSet())
		{
			Result.SetRotation(Rotation.GetValue().Quaternion());
		}
		if (Scale.IsSet())
		{
			Result.SetScale3D(Scale.GetValue());
		}
		return Result;
	}
}

bool UActorToolset::IsMovementLocked(AActor* Actor)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return false;
	}
	return Actor->IsLockLocation();
}

void UActorToolset::SetMovementLocked(AActor* Actor, bool bLocked)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Actor))
	{
		return;
	}
	if (UBlueprintEditorLibrary::GetBlueprintAsset(Actor->GetOuter()))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Actor \"%s\" is a blueprint's default. Only actors placed in a level can be locked."),
			*Actor->GetActorLabel()));
		return;
	}
	// Setting the flag does not unlock an actor that something else locks, such as a level instance, an HLOD or a
	// data layer. Try it, and put the flag back before saying so.
	const bool bWasFlagged = GetLockFlag(Actor);
	Actor->SetLockLocation(bLocked);
	const bool bNowLocked = Actor->IsLockLocation();
	Actor->SetLockLocation(bWasFlagged);
	if (bNowLocked != bLocked)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Actor \"%s\" cannot be unlocked because something other than its own setting locks it, ")
			TEXT("such as a level instance, an HLOD or a data layer."),
			*Actor->GetActorLabel()));
		return;
	}
	if (bWasFlagged == bLocked)
	{
		return;
	}
	const FScopedTransaction Transaction(LOCTEXT("SetMovementLocked", "Set Actor Movement Locked"));
	ModifyForUndo(Actor);
	Actor->SetLockLocation(bLocked);
}

TArray<FComponentPhysicsBody> UActorToolset::GetPhysicsBodies(AActor* Actor)
{
	TArray<FComponentPhysicsBody> Result;
	// GetComponents raises on a null actor and then returns nothing.
	for (UActorComponent* Component : GetComponents(Actor, UPrimitiveComponent::StaticClass()))
	{
		UPrimitiveComponent* Primitive = CastChecked<UPrimitiveComponent>(Component);
		FComponentPhysicsBody& Body = Result.AddDefaulted_GetRef();
		Body.Component = Primitive;
		Body.CollisionEnabled = Primitive->GetCollisionEnabled();
		Body.VisibilityResponse = Primitive->GetCollisionResponseToChannel(ECC_Visibility);
		// One object per body, so an instanced or skeletal mesh lists all of its bodies. An entry is null where a body was never created.
		TArray<Chaos::FPhysicsObject*> PhysicsObjects = Primitive->GetAllPhysicsObjects();
		Body.bHasPhysicsBody = PhysicsObjects.ContainsByPredicate([](const Chaos::FPhysicsObject* PhysicsObject) { return PhysicsObject != nullptr; });
		if (Body.bHasPhysicsBody)
		{
			FLockedReadPhysicsObjectExternalInterface Interface = FPhysicsObjectExternalInterface::LockRead(PhysicsObjects);
			const FBox WorldBounds = Interface->GetWorldBounds(PhysicsObjects);
			if (WorldBounds.IsValid)
			{
				Body.BodyBounds = WorldBounds;
			}
		}
	}
	return Result;
}

void UActorToolset::SetActorTransform(
	AActor* Actor, TOptional<FVector> Translation, TOptional<FRotator> Rotation, TOptional<FVector> Scale,
	bool bWorldSpace)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Actor) || !RequireMovable(Actor))
	{
		return;
	}
	const bool bIsBlueprintActor = UBlueprintEditorLibrary::GetBlueprintAsset(Actor->GetOuter()) != nullptr;
	if (bIsBlueprintActor && !GetRootComponent(Actor))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Cannot set transform on blueprint actor \"%s\" because it has no root component. ")
			TEXT("Add a SceneComponent first."), *Actor->GetActorLabel()));
		return;
	}
	// Read the current transform in the space it's written in. GetActorTransform is already the root's
	// relative transform for a blueprint actor, which only has that.
	FTransform Current = GetActorTransform(Actor);
	if (!bWorldSpace && !bIsBlueprintActor)
	{
		const USceneComponent* Root = Actor->GetRootComponent();
		Current = Root ? Root->GetRelativeTransform() : FTransform::Identity;
	}
	const FScopedTransaction Transaction(LOCTEXT("SetActorTransform", "Set Actor Transform"));
	UE::EditorToolset::SetActorTransform(Actor, WithOverrides(Current, Translation, Rotation, Scale), bWorldSpace);
}

FTransform UActorToolset::GetComponentTransform(USceneComponent* Component)
{
	if (!Component)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Component must not be null."));
		return FTransform();
	}
	const FBlueprintActorContext Context = GetBlueprintActorContext(Component);
	if (Context.Blueprint)
	{
		return ComponentTransformRelativeToActor(Component);
	}
	UE::EditorToolset::ReconcileWorldTransform(Component);
	return Component->GetComponentToWorld();
}

void UActorToolset::SetComponentTransform(
	USceneComponent* Component, TOptional<FVector> Translation, TOptional<FRotator> Rotation,
	TOptional<FVector> Scale, bool bWorldSpace)
{
	if (!Component)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Component must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Component))
	{
		return;
	}
	const AActor* OwnerActor = Cast<AActor>(Component->GetOuter());
	if (OwnerActor && !RequireMovable(OwnerActor))
	{
		return;
	}
	const FBlueprintActorContext Context = GetBlueprintActorContext(Component);
	if (bWorldSpace && !Context.Blueprint)
	{
		UE::EditorToolset::ReconcileWorldTransform(Component);
	}
	// Read the current transform in the space it's written in.
	const FTransform Xform = WithOverrides(
		bWorldSpace
			? (Context.Blueprint ? ComponentTransformRelativeToActor(Component) : Component->GetComponentToWorld())
			: Component->GetRelativeTransform(),
		Translation, Rotation, Scale);
	const FScopedTransaction Transaction(LOCTEXT("SetComponentTransform", "Set Component Transform"));
	Component->Modify();
	if (Context.Blueprint)
	{
		FTransform NewRelative = Xform;
		if (bWorldSpace)
		{
			if (USceneComponent* Parent = GetParentComponent(Component))
			{
				NewRelative = UKismetMathLibrary::MakeRelativeTransform(
					Xform, ComponentTransformRelativeToActor(Parent));
			}
		}
		Component->SetRelativeTransform(NewRelative, false, nullptr, TeleportType(true));
		UE::EditorToolset::RequireBlueprintCompiles(Context.Blueprint);
		return;
	}
	if (bWorldSpace)
	{
		Component->SetWorldTransform(Xform, false, nullptr, TeleportType(true));
	}
	else
	{
		Component->SetRelativeTransform(Xform, false, nullptr, TeleportType(true));
	}
}

void UActorToolset::LookAt(AActor* Actor, const FVector& Target)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Actor) || !RequireMovable(Actor))
	{
		return;
	}
	UBlueprint* Blueprint = UBlueprintEditorLibrary::GetBlueprintAsset(Actor->GetOuter());
	if (Blueprint)
	{
		USceneComponent* Root = GetRootComponent(Actor);
		if (!Root)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("Cannot look_at blueprint actor \"%s\" because it has no root component. ")
				TEXT("Add a SceneComponent first."), *Actor->GetActorLabel()));
			return;
		}
		const FScopedTransaction Transaction(LOCTEXT("LookAt", "Look At"));
		const FRotator Rotation = UKismetMathLibrary::FindLookAtRotation(Root->GetRelativeLocation(), Target);
		Root->Modify();
		Root->SetRelativeRotation(Rotation, false, nullptr, TeleportType(true));
		UE::EditorToolset::RequireBlueprintCompiles(Blueprint);
		return;
	}
	UE::EditorToolset::ReconcileWorldTransform(Actor);
	const FScopedTransaction Transaction(LOCTEXT("LookAt", "Look At"));
	const FRotator Rotation = UKismetMathLibrary::FindLookAtRotation(Actor->GetActorLocation(), Target);
	if (USceneComponent* Root = Actor->GetRootComponent())
	{
		Root->Modify();
	}
	Actor->SetActorRotation(Rotation, TeleportType(true));
}

USceneComponent* UActorToolset::GetRootComponent(AActor* Actor)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return nullptr;
	}
	if (USceneComponent* Root = Actor->GetRootComponent())
	{
		return Root;
	}
	TArray<FSubobjectDataHandle> Handles;
	GetSubobjectHandles(Actor, Handles);
	for (const FSubobjectDataHandle& Handle : Handles)
	{
		const FSubobjectData* Data = Handle.GetData();
		if (Data && Data->IsRootComponent())
		{
			return const_cast<USceneComponent*>(
				Cast<USceneComponent>(USubobjectDataBlueprintFunctionLibrary::GetAssociatedObject(*Data)));
		}
	}
	return nullptr;
}

AActor* UActorToolset::GetComponentActor(UActorComponent* Component)
{
	if (!Component)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Component must not be null."));
		return nullptr;
	}
	const FBlueprintActorContext Context = GetBlueprintActorContext(Component);
	if (!Context.Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Could not determine owning actor for %s."), *Component->GetName()));
		return nullptr;
	}
	return Context.Actor;
}

USceneComponent* UActorToolset::GetParentComponent(USceneComponent* Component)
{
	if (!Component)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Component must not be null."));
		return nullptr;
	}
	const FBlueprintActorContext Context = GetBlueprintActorContext(Component);
	if (!Context.Blueprint)
	{
		return Component->GetAttachParent();
	}
	TArray<FSubobjectDataHandle> Handles;
	GetSubobjectHandles(Context.Actor, Handles);
	for (const FSubobjectDataHandle& Handle : Handles)
	{
		FSubobjectData* Data = Handle.GetData();
		if (!Data || USubobjectDataBlueprintFunctionLibrary::GetAssociatedObject(*Data) != Component)
		{
			continue;
		}
		const FSubobjectDataHandle ParentHandle = Data->GetParentHandle();
		if (!ParentHandle.IsValid())
		{
			return nullptr;
		}
		const FSubobjectData* ParentData = ParentHandle.GetData();
		if (!ParentData || ParentData->IsActor())
		{
			return nullptr;
		}
		return const_cast<USceneComponent*>(
			Cast<USceneComponent>(USubobjectDataBlueprintFunctionLibrary::GetAssociatedObject(*ParentData)));
	}
	return nullptr;
}

void UActorToolset::SetParentComponent(USceneComponent* Component, USceneComponent* Parent)
{
	if (!Component)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Component must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Component))
	{
		return;
	}
	const FBlueprintActorContext Context = GetBlueprintActorContext(Component);
	if (!Context.Blueprint)
	{
		// Attaching our root to another actor's component is valid (actor attachment).
		// Reparenting root to a component within the same actor is not supported.
		if (Parent && Context.Actor && Context.Actor->GetRootComponent() == Component
			&& Parent->GetOuter() == Context.Actor)
		{
			UKismetSystemLibrary::RaiseScriptError(TEXT(
				"Cannot reparent the root component of a scene instance actor. "
				"To change the root component, use a blueprint actor."));
			return;
		}
		// Nothing to change, so there's nothing to undo. SetupAttachment sets the parent without adding the
		// component to its children, so check that it is really attached.
		if (Component->GetAttachParent() == Parent && Component->GetAttachSocketName().IsNone()
			&& (!Parent || Parent->GetAttachChildren().Contains(Component)))
		{
			return;
		}
		// Attaching to itself or to one of its own descendants always fails, so reject it before editing.
		if (Parent && (Parent == Component || Parent->IsAttachedTo(Component)))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("Cannot parent %s to %s because it would create an attachment loop."),
				*Component->GetName(), *Parent->GetName()));
			return;
		}
		const FScopedTransaction Transaction(LOCTEXT("SetParentComponent", "Set Component Parent"));
		Component->Modify();
		if (!Parent)
		{
			// Detaching records the old parent as well as the component.
			Component->DetachFromComponent(FDetachmentTransformRules::KeepWorldTransform);
			return;
		}
		// Attaching adds the component to the new parent's children without recording the parent, so undo would
		// leave it listed there. Moving from another parent records the old one, as it detaches first.
		// The children list isn't saved, so the parent isn't marked dirty.
		Parent->Modify(/*bAlwaysMarkDirty=*/false);
		// Don't cancel the transaction if this fails: when nested in a caller's transaction, Cancel() discards
		// the whole outer transaction.
		if (!Component->AttachToComponent(Parent, FAttachmentTransformRules::KeepWorldTransform))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("Failed to attach %s to %s."), *Component->GetName(), *Parent->GetName()));
		}
		return;
	}

	// Component is in a blueprint.
	if (!Parent)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("%s is in a blueprint and cannot be parented to the world."), *Component->GetName()));
		return;
	}
	if (Component == Parent)
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Cannot parent %s to itself."), *Component->GetName()));
		return;
	}

	FSubobjectDataHandle ActorHandle;
	FSubobjectDataHandle ComponentHandle;
	bool bComponentIsRoot = false;
	FSubobjectDataHandle ParentHandle;
	FSubobjectData* ParentData = nullptr;
	TArray<FSubobjectDataHandle> Handles;
	GetSubobjectHandles(Context.Actor, Handles);
	for (const FSubobjectDataHandle& Handle : Handles)
	{
		FSubobjectData* Data = Handle.GetData();
		if (!Data)
		{
			continue;
		}
		if (Data->IsActor())
		{
			ActorHandle = Handle;
			continue;
		}
		const UObject* Obj = USubobjectDataBlueprintFunctionLibrary::GetAssociatedObject(*Data);
		if (Obj == Component)
		{
			ComponentHandle = Handle;
			bComponentIsRoot = Data->IsRootComponent();
		}
		else if (Obj == Parent)
		{
			ParentHandle = Handle;
			ParentData = Data;
		}
	}
	if (!ActorHandle.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Could not find actor handle for %s."), *Context.Actor->GetName()));
		return;
	}
	if (!ComponentHandle.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Could not find subobject handle for %s."), *Component->GetName()));
		return;
	}
	if (!ParentHandle.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("%s is not a component of the same blueprint. Blueprint components can only be ")
			TEXT("parented within the same blueprint."), *Parent->GetName()));
		return;
	}

	if (bComponentIsRoot && !ParentData->CanReparent())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("%s cannot be promoted to the scene root because it is an inherited or ")
			TEXT("otherwise non-reparentable component."), *Parent->GetName()));
		return;
	}

	// Nothing to change, so there's nothing to undo. Reparenting regardless would detach and reattach the node,
	// reordering its siblings and resetting its socket.
	if (!bComponentIsRoot && Component->GetAttachSocketName().IsNone() && GetParentComponent(Component) == Parent)
	{
		return;
	}
	const FScopedTransaction Transaction(LOCTEXT("SetParentComponent", "Set Component Parent"));
	// MakeNewSceneRoot only promotes a component to be the new scene root; it cannot reparent
	// arbitrary components. Dispatch by which side is moving.
	bool bReparented = false;
	if (bComponentIsRoot)
	{
		bReparented = Sds()->MakeNewSceneRoot(ActorHandle, ParentHandle, Context.Blueprint);
	}
	else
	{
		FReparentSubobjectParams Params;
		Params.NewParentHandle = ParentHandle;
		Params.BlueprintContext = Context.Blueprint;
		Params.ActorPreviewContext = Context.Actor;
		bReparented = Sds()->ReparentSubobject(Params, ComponentHandle);
	}
	if (!bReparented)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Failed to reparent %s under %s."), *Component->GetName(), *Parent->GetName()));
	}
}

FBox UActorToolset::GetActorBounds(AActor* Actor)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return FBox(EForceInit::ForceInit);
	}
	return UE::EditorToolset::GetActorBounds(Actor);
}

TArray<UActorComponent*> UActorToolset::GetComponents(
	AActor* Actor, UClass* ComponentType, bool bIncludeEditorOnly)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return {};
	}
	// IsEditorOnlyObject ignores the editor-only flag of a class default object, so it would keep its components.
	if (!bIncludeEditorOnly && Actor->IsEditorOnly())
	{
		return {};
	}
	UClass* FilterClass = ComponentType ? ComponentType : UActorComponent::StaticClass();
	UBlueprint* Blueprint = UBlueprintEditorLibrary::GetBlueprintAsset(Actor->GetOuter());
	if (!Blueprint)
	{
		TArray<UActorComponent*> Components = Actor->K2_GetComponentsByClass(FilterClass);
		if (!bIncludeEditorOnly)
		{
			Components = RemoveEditorOnlyComponents(MoveTemp(Components));
		}
		return Components;
	}

	// For blueprint actors, K2_GetComponentsByClass returns nothing, so we must enumerate
	// subobjects via the SubobjectDataSubsystem instead.
	TArray<FSubobjectDataHandle> Handles;
	GetSubobjectHandles(Actor, Handles);
	TArray<UActorComponent*> Result;
	TSet<UActorComponent*> Seen;
	for (const FSubobjectDataHandle& Handle : Handles)
	{
		const FSubobjectData* Data = Handle.GetData();
		if (!Data || Data->IsActor())
		{
			continue;
		}
		UActorComponent* Obj = const_cast<UActorComponent*>(
			Cast<UActorComponent>(USubobjectDataBlueprintFunctionLibrary::GetAssociatedObject(*Data)));
		if (Obj && Obj->GetClass()->IsChildOf(FilterClass) && !Seen.Contains(Obj))
		{
			Seen.Add(Obj);
			Result.Add(Obj);
		}
	}
	if (!bIncludeEditorOnly)
	{
		Result = RemoveEditorOnlyComponents(MoveTemp(Result));
	}
	return Result;
}

TArray<UMaterialInterface*> UActorToolset::GetUsedMaterials(UPrimitiveComponent* Component)
{
	if (!Component)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Component must not be null."));
		return {};
	}
	// Some types assume an outer the class default object doesn't have, a landscape component casts its outer to
	// its landscape proxy, so querying one would crash.
	if (Component->HasAnyFlags(RF_ClassDefaultObject))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("%s is a class default object, pass a component instance or template."), *Component->GetPathName()));
		return {};
	}
	// Some overrides load materials, a geometry collection component loads its rest collection's materials.
	if (!UE::IsFindObjectAllowed())
	{
		UKismetSystemLibrary::RaiseScriptError(UE::ToolsetRegistry::MakeUnsafeReadError(Component->GetPathName(), TEXT("queried for materials")));
		return {};
	}
	TArray<UMaterialInterface*> Materials;
	Component->GetUsedMaterials(Materials);

	TArray<UMaterialInterface*> Result;
	for (UMaterialInterface* Material : Materials)
	{
		if (Material)
		{
			Result.AddUnique(Material);
		}
	}
	return Result;
}

UActorComponent* UActorToolset::AddComponent(UObject* Owner, UClass* ComponentType, const FString& Name)
{
	// The helper opens the transaction once its argument checks pass.
	return UE::EditorToolset::AddComponent(Owner, ComponentType, Name, LOCTEXT("AddComponent", "Add Component"));
}

void UActorToolset::RemoveComponent(UActorComponent* Component)
{
	if (!Component)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Component must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(Component))
	{
		return;
	}
	UObject* Outer = Component->GetOuter();
	UBlueprint* Blueprint = nullptr;
	AActor* Actor = nullptr;
	if (AActor* OuterActor = Cast<AActor>(Outer))
	{
		Actor = OuterActor;
		Blueprint = UBlueprintEditorLibrary::GetBlueprintAsset(Actor->GetOuter());
	}
	else
	{
		Blueprint = UBlueprintEditorLibrary::GetBlueprintAsset(Outer);
		if (!Blueprint)
		{
			UKismetSystemLibrary::RaiseScriptError(
				FString::Printf(TEXT("%s is not owned by an Actor or Blueprint."), *Component->GetName()));
			return;
		}
		Actor = Cast<AActor>(GetDefaultObjectForBlueprint(Blueprint));
		if (!Actor)
		{
			UKismetSystemLibrary::RaiseScriptError(
				FString::Printf(TEXT("%s is not owned by an Actor Blueprint."), *Component->GetName()));
			return;
		}
	}

	FSubobjectDataHandle ActorHandle;
	FSubobjectDataHandle ComponentHandle;
	TArray<FSubobjectDataHandle> Handles;
	GetSubobjectHandles(Actor, Handles);
	for (const FSubobjectDataHandle& Handle : Handles)
	{
		FSubobjectData* Data = Handle.GetData();
		if (!Data)
		{
			continue;
		}
		if (Data->IsActor())
		{
			ActorHandle = Handle;
		}
		else if (USubobjectDataBlueprintFunctionLibrary::GetAssociatedObject(*Data) == Component)
		{
			ComponentHandle = Handle;
		}
		if (ActorHandle.IsValid() && ComponentHandle.IsValid())
		{
			break;
		}
	}

	if (!ActorHandle.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Could not find actor handle for %s."), *Actor->GetName()));
		return;
	}
	if (!ComponentHandle.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Could not find subobject handle for %s."), *Component->GetName()));
		return;
	}

	// Named before the delete: removing a Blueprint component renames its template to a trash name
	// (Light_REMOVED_<guid>), which is not the name the caller knows it by.
	const FName ComponentName = ComponentHandle.GetData()->GetVariableName();

	if (!ComponentHandle.GetData()->CanDelete())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Cannot remove %s: %s"), *ComponentName.ToString(),
			*DescribeWhyNotDeletable(*ComponentHandle.GetData(), Blueprint)));
		return;
	}
	// Found before the delete, while the variable still exists, for the error if the graphs break.
	const TArray<FString> NodesUsingComponent = Blueprint
		? FindNodesUsingComponent(Blueprint, ComponentHandle.GetData()->GetVariableName())
		: TArray<FString>();

	const FScopedTransaction Transaction(LOCTEXT("RemoveComponent", "Remove Component"));
	const int32 Deleted = Blueprint
		? Sds()->DeleteSubobject(ActorHandle, ComponentHandle, Blueprint)
		: Sds()->K2_DeleteSubobjectFromInstance(ActorHandle, ComponentHandle);
	if (Deleted <= 0)
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Failed to remove component %s."), *ComponentName.ToString()));
		return;
	}

	if (Blueprint)
	{
		UE::EditorToolset::RequireBlueprintCompiles(Blueprint, NodesUsingComponent.IsEmpty() ? FString()
			: FString::Printf(TEXT("%s was removed, but these nodes used it: %s."), *ComponentName.ToString(),
				*FString::Join(NodesUsingComponent, TEXT(", "))));
	}
}

FString UActorToolset::Diff(AActor* OldActor, AActor* NewActor)
{
	return UE::EditorToolset::DiffActors(OldActor, NewActor);
}

FString UActorToolset::GetCanonicalActorState(AActor* Actor)
{
	if (!Actor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Actor must not be null."));
		return FString();
	}
	return UE::ToolsetRegistry::ToCanonicalJsonString(
		MakeShared<FJsonValueObject>(UE::ToolsetRegistry::CanonicalActorStateJson(Actor)));
}

USubobjectDataSubsystem* UActorToolset::Sds()
{
	return USubobjectDataSubsystem::Get();
}

void UActorToolset::GetSubobjectHandles(AActor* Actor, TArray<FSubobjectDataHandle>& OutHandles)
{
	OutHandles.Reset();
	if (UE::EditorToolset::RefuseWhileComponentsUnlistable(Actor))
	{
		return;
	}
	if (USubobjectDataSubsystem* Subsystem = Sds())
	{
		Subsystem->GatherSubobjectData(Actor, OutHandles);
	}
}

UActorToolset::FBlueprintActorContext UActorToolset::GetBlueprintActorContext(UActorComponent* Component)
{
	if (!Component)
	{
		return {};
	}
	if (AActor* OuterActor = Cast<AActor>(Component->GetOuter()))
	{
		return {UBlueprintEditorLibrary::GetBlueprintAsset(OuterActor->GetOuter()), OuterActor};
	}
	UBlueprint* Blueprint = UBlueprintEditorLibrary::GetBlueprintAsset(Component->GetOuter());
	if (!Blueprint)
	{
		return {};
	}
	AActor* Actor = Cast<AActor>(GetDefaultObjectForBlueprint(Blueprint));
	if (!Actor)
	{
		return {};
	}
	// Verify the component actually belongs to this blueprint via SDS to avoid false positives
	// from GetBlueprintAsset returning stale results.
	TArray<FSubobjectDataHandle> Handles;
	GetSubobjectHandles(Actor, Handles);
	for (const FSubobjectDataHandle& Handle : Handles)
	{
		const FSubobjectData* Data = Handle.GetData();
		if (Data && USubobjectDataBlueprintFunctionLibrary::GetAssociatedObject(*Data) == Component)
		{
			return {Blueprint, Actor};
		}
	}
	return {};
}

UObject* UActorToolset::GetDefaultObjectForBlueprint(UBlueprint* Blueprint)
{
	return (Blueprint && Blueprint->GeneratedClass) ? Blueprint->GeneratedClass->GetDefaultObject() : nullptr;
}

FTransform UActorToolset::ComponentTransformRelativeToActor(USceneComponent* Component)
{
	FTransform Xform = Component->GetRelativeTransform();
	USceneComponent* Parent = GetParentComponent(Component);
	while (Parent)
	{
		Xform = UKismetMathLibrary::ComposeTransforms(Xform, Parent->GetRelativeTransform());
		Parent = GetParentComponent(Parent);
	}
	return Xform;
}

FString UActorToolset::DescribeWhyNotDeletable(const FSubobjectData& Data, const UBlueprint* Blueprint)
{
	if (Data.IsDefaultSceneRoot() && Blueprint)
	{
		return TEXT("it is the Blueprint's DefaultSceneRoot, which cannot be deleted. To replace it, add the new ")
			TEXT("root with AddComponent, then call SetParentComponent with the DefaultSceneRoot as the component ")
			TEXT("and the new root as the parent; that removes the DefaultSceneRoot.");
	}
	if (Data.IsInheritedComponent())
	{
		return TEXT("it is inherited from the parent class, so only the class that declares it can remove it.");
	}
	if (Data.IsChildActor() || Data.IsChildActorSubtreeObject())
	{
		return TEXT("it belongs to a child actor, so it is removed from the child actor's own Blueprint.");
	}
	return TEXT("the editor does not allow deleting it.");
}

TArray<FString> UActorToolset::FindNodesUsingComponent(UBlueprint* Blueprint, FName VariableName)
{
	TArray<FString> Result;
	for (UEdGraph* Graph : UBlueprintEditorLibrary::ListGraphs(Blueprint))
	{
		const auto Describe = [&Result, Graph](const UEdGraphNode* Node)
		{
			Result.AddUnique(FString::Printf(
				TEXT("'%s' in %s"), *Node->GetNodeTitle(ENodeTitleType::ListView).ToString(), *Graph->GetName()));
		};
		for (const UEdGraphNode* Node : Graph->Nodes)
		{
			const UK2Node_Variable* Variable = Cast<UK2Node_Variable>(Node);
			const UK2Node_ComponentBoundEvent* BoundEvent = Cast<UK2Node_ComponentBoundEvent>(Node);
			if (BoundEvent && BoundEvent->ComponentPropertyName == VariableName)
			{
				Describe(Node);
			}
			else if (Variable && Variable->GetVarName() == VariableName)
			{
				// Deleting the component removes its variable nodes, so the nodes they fed are the ones left broken.
				for (const UEdGraphPin* Pin : Node->Pins)
				{
					for (const UEdGraphPin* Linked : Pin->LinkedTo)
					{
						Describe(Linked->GetOwningNode());
					}
				}
			}
		}
	}
	return Result;
}

#undef LOCTEXT_NAMESPACE

