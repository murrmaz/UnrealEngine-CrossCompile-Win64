// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "WidgetBlueprintEditorSubsystem.h"

#include "Animation/MovieScene2DTransformSection.h"
#include "Animation/MovieSceneWidgetMaterialTrack.h"
#include "Animation/WidgetAnimation.h"
#include "Animation/WidgetAnimationBinding.h"
#include "AssetRegistry/AssetRegistryHelpers.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Binding/PropertyBinding.h"
#include "Blueprint/UserWidget.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "UObject/GarbageCollection.h"
#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/WidgetNavigation.h"
#include "Blueprint/WidgetTree.h"
#include "BlueprintEditorLibrary.h"
#include "Components/CanvasPanel.h"
#include "Components/CanvasPanelSlot.h"
#include "Components/ContentWidget.h"
#include "Components/NamedSlot.h"
#include "Components/NamedSlotInterface.h"
#include "Components/PanelSlot.h"
#include "Components/PanelWidget.h"
#include "CoreGlobals.h"
#include "Dialogs/Dialogs.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "IHasClipboardExtensibility.h"
#include "K2Node_BaseMCDelegate.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CallFunctionOnMember.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_DynamicCast.h"
#include "K2Node_GetArrayItem.h"
#include "K2Node_Knot.h"
#include "K2Node_Select.h"
#include "K2Node_StructMemberGet.h"
#include "K2Node_Variable.h"
#include "K2Node_VariableGet.h"
#include "EdGraphSchema_K2.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetNameValidators.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Modules/ModuleManager.h"
#include "MovieScene.h"
#include "MovieScenePossessable.h"
#include "ScopedTransaction.h"
#include "Templates/WidgetTemplateBlueprintClass.h"
#include "Templates/WidgetTemplateClass.h"
#include "Templates/WidgetTemplateImageClass.h"
#include "UIComponentUtils.h"
#include "UMGEditorModule.h"
#include "UMGEditorProjectSettings.h"
#include "UObject/EnumProperty.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "ImageUtils.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"
#include "Serialization/BufferArchive.h"
#include "Settings/WidgetDesignerSettings.h"
#include "WidgetPaletteFavorites.h"
#include "Engine/Texture2D.h"
#include "UObject/GCObjectScopeGuard.h"
#include "UObject/ObjectRedirector.h"
#include "UObject/ScriptInterface.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "WidgetBlueprint.h"
#include "WidgetBlueprintEditor.h"
#include "WidgetBlueprintEditorUtils.h"
#include "WidgetObjectTextFactory.h"
#include "Widgets/Layout/SConstraintCanvas.h"
#include "K2Node_BaseMCDelegate.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CallParentFunction.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_Event.h"
#include "K2Node_Variable.h"
#include "ScopedTransaction.h"
#include "Templates/WidgetTemplateBlueprintClass.h"
#include "Templates/WidgetTemplateImageClass.h"
#include "AssetRegistry/AssetData.h"
#include "Blueprint/BlueprintSupport.h"
#include "Blueprint/BlueprintExtension.h"
#include "Editor.h"
#include "EdGraph/EdGraph.h"
#include "IMessageLogListing.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Kismet2/CompilerResultsLog.h"
#include "MovieSceneBinding.h"
#include "Tracks/MovieScenePropertyTrack.h"
#include "WidgetBlueprintExtension.h"
#include "UObject/MetaData.h"
#include "UObject/UObjectHash.h"
#include "UObject/UnrealType.h"
#include "UIComponentWidgetBlueprintExtension.h"
#include "AssetScriptingUtils.h"
#include "AssetToolsModule.h"
#include "Interfaces/IPluginManager.h"
#include "PropertyAccessCheck.h"
#include "IAssetTools.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"

#define LOCTEXT_NAMESPACE "UMG"

namespace Private
{
	FName SanitizeWidgetName(const FString& NewName, const FName CurrentName)
	{
		FString GeneratedName = SlugStringForValidName(NewName);

		// If the new name is empty (for example, because it was composed entirely of invalid characters).
		// then we'll use the current name
		if (GeneratedName.IsEmpty())
		{
			return CurrentName;
		}

		const FName GeneratedFName(*GeneratedName);
		check(GeneratedFName.IsValidXName(INVALID_OBJECTNAME_CHARACTERS));

		return GeneratedFName;
	}

	FWidgetBlueprintEditor* GetWidgetBlueprintEditorIfOpen(UWidgetBlueprint* WidgetBlueprint)
	{
		constexpr bool bFocusIfOpen = false;
		return static_cast<FWidgetBlueprintEditor*>(GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(WidgetBlueprint, bFocusIfOpen));
	}

	UWidget* GetPreviewWidgetFromTemplate(FWidgetBlueprintEditor* BlueprintEditor, UWidget* TemplateWidget)
	{
		if (TemplateWidget && BlueprintEditor)
		{
			if (UUserWidget* PreviewRoot = BlueprintEditor->GetPreview())
			{
				UWidget* PreviewWidget = PreviewRoot->GetWidgetFromName(TemplateWidget->GetFName());
				return PreviewWidget;
			}
		}
		return nullptr;
	}

	/** Design time instance for rendering to an image; an open designer's preview would add dashed outlines. */
	UUserWidget* CreateUserWidgetForImage(UWidgetBlueprint* WidgetBlueprint)
	{
		// The setting that turns off PreConstruct in the designer also applies here, since unsafe PreConstruct code can crash at design time.
		EWidgetDesignFlags DesignFlags = EWidgetDesignFlags::Designing;
		if (GetDefault<UWidgetDesignerSettings>()->bExecutePreConstructEvent)
		{
			DesignFlags |= EWidgetDesignFlags::ExecutePreConstruct;
		}

		return FWidgetBlueprintEditorUtils::CreateUserWidgetFromBlueprint(
			GEditor->GetEditorWorldContext().World(),
			WidgetBlueprint,
			FWidgetBlueprintEditorUtils::FCreateWidgetFromBlueprintParams{ DesignFlags });
	}

	/** Content that WidgetBlueprint and its ancestors below TreeOwner put into TreeOwner's UNamedSlots, keyed by slot name. */
	TMap<FName, UWidget*> CollectInheritedNamedSlotContent(const UWidgetBlueprint* WidgetBlueprint, const UWidgetBlueprint* TreeOwner)
	{
		TMap<FName, UWidget*> ContentBySlotName;
		for (const UWidgetBlueprint* Current = WidgetBlueprint; Current && Current != TreeOwner;
			Current = Cast<UWidgetBlueprint>(UBlueprint::GetBlueprintFromClass(Current->ParentClass)))
		{
			if (!Current->WidgetTree)
			{
				continue;
			}

			for (const TPair<FName, TObjectPtr<UWidget>>& Binding : Current->WidgetTree->NamedSlotBindings)
			{
				if (Binding.Value)
				{
					ContentBySlotName.Add(Binding.Key, Binding.Value);
				}
			}
		}
		return ContentBySlotName;
	}

	/** InheritedSlotContent is visited as the content of the UNamedSlot with the same name. */
	void WalkImpl(
		const UWidget* Widget, const int32 Depth, const FName SlotName,
		const int32 MaxDepth, const TFunctionRef<void(const UWidget*, int32, FName)>& Visitor,
		const TMap<FName, UWidget*>& InheritedSlotContent, TSet<const UWidget*>& Visited)
	{
		if (!Widget || Visited.Contains(Widget))
			return;

		Visited.Add(Widget);

		Visitor(Widget, Depth, SlotName);

		if (MaxDepth >= 0 && Depth >= MaxDepth)
			return;

		if (Widget->IsA<UNamedSlot>())
		{
			if (UWidget* const* Content = InheritedSlotContent.Find(Widget->GetFName()))
			{
				WalkImpl(*Content, Depth + 1, Widget->GetFName(), MaxDepth, Visitor, InheritedSlotContent, Visited);
			}
		}

		if (const UPanelWidget* Panel = Cast<const UPanelWidget>(Widget))
		{
			for (int32 i = 0; i < Panel->GetChildrenCount(); ++i)
			{
				WalkImpl(Panel->GetChildAt(i), Depth + 1, NAME_None, MaxDepth, Visitor, InheritedSlotContent, Visited);
			}
		}

		if (const INamedSlotInterface* NamedSlot = Cast<const INamedSlotInterface>(Widget))
		{
			TArray<FName> SlotNames;
			NamedSlot->GetSlotNames(SlotNames);

			for (const FName& ChildSlotName : SlotNames)
			{
				if (const UWidget* Content = NamedSlot->GetContentForSlot(ChildSlotName))
				{
					WalkImpl(Content, Depth + 1, ChildSlotName, MaxDepth, Visitor, InheritedSlotContent, Visited);
				}
			}
		}
	}
}

bool UWidgetBlueprintEditorSubsystem::DoesPropertyExistInClass(UClass* Class, FProperty* Property, FText& OutError)
{
	if (!Class || !Property)
	{
		OutError = NSLOCTEXT("UMG", "PropertyExistCheck_InvalidArgs", "Cannot check property existence: missing class or property.");
		return false;
	}
	FProperty* FoundProperty = Class->FindPropertyByName(Property->GetFName());
	if (!FoundProperty)
	{
		OutError = FText::Format(
			NSLOCTEXT("UMG", "PropertyExistCheck_NameMissing", "Property '{0}' does not exist on class '{1}'."),
			FText::FromName(Property->GetFName()),
			FText::FromString(Class->GetName()));
		return false;
	}
	if (!FoundProperty->SameType(Property))
	{
		OutError = FText::Format(
			NSLOCTEXT("UMG", "PropertyExistCheck_TypeMismatch", "Property '{0}' on class '{1}' has type '{2}' which is not compatible with the original type '{3}'."),
			FText::FromName(Property->GetFName()),
			FText::FromString(Class->GetName()),
			FText::FromString(FoundProperty->GetClass()->GetName()),
			FText::FromString(Property->GetClass()->GetName()));
		return false;
	}
	return true;
}

bool UWidgetBlueprintEditorSubsystem::DoesFunctionExistInClass(UClass* Class, UFunction* Function, FText& OutError)
{
	if (!Class || !Function)
	{
		OutError = NSLOCTEXT("UMG", "FunctionExistCheck_InvalidArgs", "Cannot check function existence: missing class or function.");
		return false;
	}
	UFunction* FoundFunction = Class->FindFunctionByName(Function->GetFName());
	if (!FoundFunction)
	{
		OutError = FText::Format(
			NSLOCTEXT("UMG", "FunctionExistCheck_NameMissing", "Function '{0}' does not exist on class '{1}'."),
			FText::FromName(Function->GetFName()),
			FText::FromString(Class->GetName()));
		return false;
	}
	if (!FoundFunction->IsSignatureCompatibleWith(Function))
	{
		OutError = FText::Format(
			NSLOCTEXT("UMG", "FunctionExistCheck_SignatureMismatch", "Function '{0}' on class '{1}' has a signature incompatible with the original on class '{2}'."),
			FText::FromName(Function->GetFName()),
			FText::FromString(Class->GetName()),
			FText::FromString(Function->GetOuterUClass() ? Function->GetOuterUClass()->GetName() : FString(TEXT("?"))));
		return false;
	}
	return true;
}

UWidgetBlueprint* UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(UObject* InParent, FName Name, EBlueprintType BlueprintType, TSubclassOf<UUserWidget> ParentClass, TSubclassOf<UWidget> RootWidgetClass, FName CallingContext, bool bRegisterAndCompile)
{
	if (!InParent || Name.IsNone() || !ParentClass)
	{
		return nullptr;
	}

	UWidgetBlueprint* BP = Cast<UWidgetBlueprint>(
		FKismetEditorUtilities::CreateBlueprint(
			ParentClass,
			InParent,
			Name,
			BlueprintType,
			UWidgetBlueprint::StaticClass(),
			UWidgetBlueprintGeneratedClass::StaticClass(),
			CallingContext));

	if (!BP)
	{
		return nullptr;
	}

	// Optionally set a root widget.
	if (BP->WidgetTree->RootWidget == nullptr)
	{
		if (TSubclassOf<UPanelWidget> RootWidgetPanel = static_cast<UClass*>(RootWidgetClass))
		{
			UWidget* Root = BP->WidgetTree->ConstructWidget<UWidget>(RootWidgetPanel);
			BP->WidgetTree->RootWidget = Root;
			BP->OnVariableAdded(Root->GetFName());
		}
	}

	BP->bCanCallInitializedWithoutPlayerContext = GetDefault<UUMGEditorProjectSettings>()->bCanCallInitializedWithoutPlayerContext;

	{
		IUMGEditorModule::FWidgetBlueprintCreatedArgs Args;
		Args.ParentClass = ParentClass;
		Args.Blueprint = BP;

		IUMGEditorModule& UMGEditor = FModuleManager::LoadModuleChecked<IUMGEditorModule>("UMGEditor");
		UMGEditor.OnWidgetBlueprintCreated().Broadcast(Args);
	}

	if (bRegisterAndCompile)
	{
		BP->MarkPackageDirty();
		FKismetEditorUtilities::CompileBlueprint(BP);
		FAssetRegistryModule::AssetCreated(BP);
	}

	return BP;
}

bool UWidgetBlueprintEditorSubsystem::CanAddToParent(UWidgetBlueprint* WidgetBlueprint, UWidget* ParentWidget, FText& OutErrorMessage)
{
	if (ParentWidget && WidgetBlueprint->WidgetTree->FindWidget(ParentWidget->GetFName()) != ParentWidget)
	{
		OutErrorMessage = LOCTEXT("ParentNotInBlueprint", "Parent widget is not in the widget blueprint's widget tree.");
		return false;
	}

	FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);
	UWidget* ParentPreviewWidget = Private::GetPreviewWidgetFromTemplate(BlueprintEditor, ParentWidget);

	if (ParentPreviewWidget && ParentPreviewWidget->IsLockedInDesigner())
	{
		OutErrorMessage = LOCTEXT("LockedWidget", "Widget is locked.");
		return false;
	}

	if (ParentWidget)
	{
		UPanelWidget* NewParent = Cast<UPanelWidget>(ParentWidget);
		if (!NewParent)
		{
			OutErrorMessage = LOCTEXT("CantHaveChildren", "Widget can't have children.");
			return false;
		}

		if (!NewParent->CanAddMoreChildren())
		{
			OutErrorMessage = LOCTEXT("NoAdditionalChildren", "Widget can't accept additional children.");
			return false;
		}
	}
	else if (WidgetBlueprint->WidgetTree->RootWidget != nullptr)
	{
		OutErrorMessage = LOCTEXT("NullParentWithRoot", "Parent widget is null. A valid parent widget is required because the widget blueprint already has a root widget.");
		return false;
	}

	return true;
}

UWidget* UWidgetBlueprintEditorSubsystem::CreateWidgetFromAsset(UWidgetBlueprint* WidgetBlueprint, const FAssetData& AssetData, UWidgetTree* RootWidgetTree, FText& OutErrorMessage)
{
	if (!WidgetBlueprint)
	{
		OutErrorMessage = LOCTEXT("InvalidWidgetBlueprint", "Widget blueprint is invalid. Can't construct a widget without a widget blueprint");
		return nullptr;
	}
	 
	RootWidgetTree = RootWidgetTree ? RootWidgetTree : WidgetBlueprint->WidgetTree.Get();

	if (!ensure(RootWidgetTree))
	{
		OutErrorMessage = LOCTEXT("InvalidWidgetTree", "Widget tree is invalid. Can't construct a widget without a widget tree");
		return nullptr;
	}

	UWidget* Widget = nullptr;

	bool CodeClass = AssetData.AssetClassPath == FTopLevelAssetPath(TEXT("/Script/CoreUObject"), TEXT("Class"));
	FString ClassName = CodeClass ? AssetData.GetObjectPathString() : AssetData.AssetClassPath.ToString();
	UClass* AssetClass = FindObject<UClass>(nullptr, *ClassName);

	if (!AssetClass)
	{
		ensure(false);
		OutErrorMessage = LOCTEXT("InvalidWidgetClass", "Can't export a valid class from the asset. Widget won't be constructed");
		return nullptr;
	}

	if (FWidgetTemplateBlueprintClass::Supports(AssetClass))
	{
		// Allows a UMG Widget Blueprint to be dragged from the Content Browser to another Widget Blueprint...as long as we're not trying to place a
		// blueprint inside itself.
		FString BlueprintPath = WidgetBlueprint->GetPathName();
		if (BlueprintPath != AssetData.GetSoftObjectPath().ToString())
		{
			Widget = FWidgetTemplateBlueprintClass(AssetData).Create(RootWidgetTree);
		}
	}
	else if (CodeClass && AssetClass && AssetClass->IsChildOf(UWidget::StaticClass()))
	{
		Widget = FWidgetTemplateClass(AssetClass).Create(RootWidgetTree);
	}
	else if (FWidgetTemplateImageClass::Supports(AssetClass))
	{
		Widget = FWidgetTemplateImageClass(AssetData).Create(RootWidgetTree);
	}
	else
	{
		OutErrorMessage = LOCTEXT("UnsupportedAssetClass", "Can't construct a widget using the passed class because it is unsupported.");
	}

	// Check to make sure that this widget can be added to the current blueprint
	if (Cast<UUserWidget>(Widget) && !WidgetBlueprint->IsWidgetFreeFromCircularReferences(Cast<UUserWidget>(Widget)))
	{
		RemoveTransientWidgetFromTree(WidgetBlueprint, Widget);
		OutErrorMessage = LOCTEXT("CircularDependencyWidget", "Circular dependency detected. Can't construct a widget in the widget blueprint");
		return nullptr;
	}

	return Widget;
}

UWidget* UWidgetBlueprintEditorSubsystem::CreateWidgetFromClass(UWidgetBlueprint* WidgetBlueprint, TSubclassOf<UWidget> WidgetClass, bool bCreatedFromPalette, FText& OutErrorMessage)
{
	if (!WidgetBlueprint)
	{
		OutErrorMessage = LOCTEXT("InvalidWidgetBlueprint", "Widget blueprint is invalid. Can't construct a widget without a widget blueprint");
		return nullptr;
	}

	if (!ensure(WidgetBlueprint->WidgetTree))
	{
		OutErrorMessage = LOCTEXT("InvalidWidgetTree", "Widget tree is invalid. Can't construct a widget without a widget tree");
		return nullptr;
	}

	if (!WidgetClass)
	{
		OutErrorMessage = LOCTEXT("NullWidgetClass", "Widget class is invalid. Can't construct a widget without a class");
		return nullptr;
	}

	if (WidgetClass->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated))
	{
		OutErrorMessage = LOCTEXT("AbstractOrDeprecatedWidgetClass", "Can't construct a widget from an abstract or deprecated class.");
		return nullptr;
	}

	UWidget* NewWidget = WidgetBlueprint->WidgetTree->ConstructWidget<UWidget>(WidgetClass);

	if (bCreatedFromPalette)
	{
		NewWidget->CreatedFromPalette();
	}

	if (UUserWidget* NewUserWidget = Cast<UUserWidget>(NewWidget))
	{
		if (!WidgetBlueprint->IsWidgetFreeFromCircularReferences(NewUserWidget))
		{
			RemoveTransientWidgetFromTree(WidgetBlueprint, NewWidget);
			OutErrorMessage = LOCTEXT("CircularDependencyWidget", "Circular dependency detected. Can't construct a widget in the widget blueprint");
			return nullptr;
		}
	}

	return NewWidget;
}

bool UWidgetBlueprintEditorSubsystem::AddWidget(UWidgetBlueprint* WidgetBlueprint, UWidget* NewWidget, UWidget* ParentWidget, int32 ChildIndex, FText& OutErrorMessage)
{
	if (!WidgetBlueprint)
	{
		OutErrorMessage = LOCTEXT("NoWidgetBlueprint", "Can't add widget without a valid WidgetBlueprint to add to.");
		return false;
	}

	if (!NewWidget)
	{
		OutErrorMessage = LOCTEXT("NoWidget", "The widget instance to add is not valid.");
		return false;
	}

	if (!CanAddToParent(WidgetBlueprint, ParentWidget, OutErrorMessage))
	{
		RemoveTransientWidgetFromTree(WidgetBlueprint, NewWidget);
		return false;
	}

	// Are we adding to the root?
	if (!ParentWidget && WidgetBlueprint->WidgetTree->RootWidget == nullptr)
	{
		// TODO UMG Allow showing a preview of this.
		FScopedTransaction Transaction(LOCTEXT("AddWidgetFromTemplate", "Add Widget"));

		WidgetBlueprint->WidgetTree->SetFlags(RF_Transactional);
		WidgetBlueprint->WidgetTree->Modify();
		WidgetBlueprint->WidgetTree->RootWidget = NewWidget;
		WidgetBlueprint->OnVariableAdded(NewWidget->GetFName());
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);

		return true;
	}
	// Are we adding to a panel?
	else if (UPanelWidget* Parent = Cast<UPanelWidget>(ParentWidget))
	{
		FScopedTransaction Transaction(LOCTEXT("AddWidgetFromTemplate", "Add Widget"));

		WidgetBlueprint->WidgetTree->SetFlags(RF_Transactional);
		WidgetBlueprint->WidgetTree->Modify();

		Parent->SetFlags(RF_Transactional);
		Parent->Modify();
		UPanelSlot* NewSlot = nullptr;
		if (ChildIndex > -1)
		{
			NewSlot = Parent->InsertChildAt(ChildIndex, NewWidget);
		}
		else
		{
			NewSlot = Parent->AddChild(NewWidget);
		}
		check(NewSlot);

		WidgetBlueprint->OnVariableAdded(NewWidget->GetFName());

		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
		return true;
	}

	return false;
}

bool UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(UWidgetBlueprint* WidgetBlueprint, UWidget* ChildWidget, UWidget* ParentWidget)
{
	if (!WidgetBlueprint || !ChildWidget || !ParentWidget)
	{
		return true;
	}

	// A widget cannot be its own parent; the walk below only visits descendants.
	if (ParentWidget == ChildWidget)
	{
		return false;
	}

	bool bFoundParentInChildSet = false;
	WidgetBlueprint->WidgetTree->ForWidgetAndChildren(ChildWidget, [&](UWidget* Widget) {
		if (ParentWidget == Widget)
		{
			bFoundParentInChildSet = true;
		}
		});

	return !bFoundParentInChildSet;
}

void UWidgetBlueprintEditorSubsystem::ImportPropertiesFromText(
	UPanelSlot* Slot, const UClass* SourceSlotClass, const TMap<FName, FString>& ExportedProperties)
{
	if (!Slot || !SourceSlotClass)
	{
		return;
	}

	auto GetPropertyEnum = [](const FProperty* Property) -> const UEnum*
	{
		if (const FEnumProperty* EnumProperty = CastField<FEnumProperty>(Property))
		{
			return EnumProperty->GetEnum();
		}
		if (const FByteProperty* ByteProperty = CastField<FByteProperty>(Property))
		{
			return ByteProperty->Enum;
		}
		return nullptr;
	};

	// The one editable property of Class typed as Enum, or null when there is none or more than one
	auto FindUniqueEnumProperty = [&GetPropertyEnum](const UClass* Class, const UEnum* Enum) -> const FProperty*
	{
		const FProperty* Found = nullptr;
		for (TFieldIterator<FProperty> PropertyIt(Class); PropertyIt; ++PropertyIt)
		{
			if (PropertyIt->HasAllPropertyFlags(CPF_Edit) && GetPropertyEnum(*PropertyIt) == Enum)
			{
				if (Found)
				{
					return nullptr;
				}
				Found = *PropertyIt;
			}
		}
		return Found;
	};

	// Slot classes name alignment differently (USafeZoneSlot::HAlign, UOverlaySlot::HorizontalAlignment), so unmatched enums match by type
	TMap<FName, FString> SlotProperties = ExportedProperties;
	for (const TPair<FName, FString>& Exported : ExportedProperties)
	{
		if (FindFProperty<FProperty>(Slot->GetClass(), Exported.Key))
		{
			continue;
		}
		const UEnum* Enum = GetPropertyEnum(FindFProperty<FProperty>(SourceSlotClass, Exported.Key));
		const FProperty* TargetProperty =
			Enum && FindUniqueEnumProperty(SourceSlotClass, Enum) ? FindUniqueEnumProperty(Slot->GetClass(), Enum) : nullptr;
		if (TargetProperty && !SlotProperties.Contains(TargetProperty->GetFName()))
		{
			SlotProperties.Add(TargetProperty->GetFName(), Exported.Value);
		}
	}
	FWidgetBlueprintEditorUtils::ImportPropertiesFromText(Slot, SlotProperties);
}

bool UWidgetBlueprintEditorSubsystem::MoveWidget(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, UPanelWidget* NewParent, int32 ChildIndex, FText& OutErrorMessage)
{
	if (!WidgetBlueprint || !Widget || !NewParent)
	{
		OutErrorMessage = LOCTEXT("CantMoveWidgetWithoutValidParameters", "A valid widget instance, parent instance, and widget blueprint is required to move a widget.");
		return false;
	}

	if (WidgetBlueprint->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
	{
		OutErrorMessage = LOCTEXT("CantMoveWidgetNotInBlueprint", "Widget is not in the widget blueprint's widget tree. Widgets can only move within one widget blueprint.");
		return false;
	}

	if (!CanAddToParent(WidgetBlueprint, NewParent, OutErrorMessage))
	{
		return false;
	}

	if (!IsParentChildCycleFree(WidgetBlueprint, Widget, NewParent))
	{
		OutErrorMessage = LOCTEXT("CantMakeWidgetChildOfItsChildren", "Can't make widget a child of its children.");
		return false;
	}

	NewParent->SetFlags(RF_Transactional);
	NewParent->Modify();

	Widget->SetFlags(RF_Transactional);
	Widget->Modify();
	if (ChildIndex > -1)
	{
		// If we're inserting at an index, and the widget we're moving is already
		// in the hierarchy before the point we're moving it to, we need to reduce the index
		// count by one, because the whole set is about to be shifted when it's removed.
		const bool bInsertInSameParent = Widget->GetParent() == NewParent;
		const bool bNeedToDropIndex = NewParent->GetChildIndex(Widget) < ChildIndex;

		if (bInsertInSameParent && bNeedToDropIndex)
		{
			ChildIndex = ChildIndex - 1;
		}
	}

	// We don't know if this widget is being removed from a named slot and RemoveFromParent is not enough to take care of this
	UWidget* NamedSlotHostWidget = FWidgetBlueprintEditorUtils::FindNamedSlotHostWidgetForContent(Widget, WidgetBlueprint->WidgetTree);
	if (NamedSlotHostWidget != nullptr)
	{
		if (TScriptInterface<INamedSlotInterface> NamedSlotHost = TScriptInterface<INamedSlotInterface>(NamedSlotHostWidget))
		{
			NamedSlotHostWidget->SetFlags(RF_Transactional);
			NamedSlotHostWidget->Modify();
			FWidgetBlueprintEditorUtils::RemoveNamedSlotHostContent(Widget, NamedSlotHost);
		}
	}

	// If this widget inherits from another one, we can't access the inherited named slots by traversing the widget tree from its root.
	// So we have to look at the NamedSlotBindings to find a named slot for the moved content.
	else if (WidgetBlueprint->ParentClass && WidgetBlueprint->ParentClass != UUserWidget::StaticClass())
	{
		TArray<FName> SlotNames;
		WidgetBlueprint->WidgetTree->GetSlotNames(SlotNames);
		for (FName SlotName : SlotNames)
		{
			if (UWidget* SlotContent = WidgetBlueprint->WidgetTree->GetContentForSlot(SlotName))
			{
				if (SlotContent == Widget)
				{
					WidgetBlueprint->WidgetTree->SetContentForSlot(SlotName, nullptr);
				}
			}
		}
	}

	const FName OriginalWidgetName = Widget->GetFName();
	UPanelWidget* OriginalParent = Widget->GetParent();
	UWidgetBlueprint* OriginalBP = nullptr;

	// The widget's parent is changing
	if (OriginalParent != NewParent)
	{
		NewParent->SetFlags(RF_Transactional);
		NewParent->Modify();

		WidgetBlueprint->WidgetTree->SetFlags(RF_Transactional);
		WidgetBlueprint->WidgetTree->Modify();

		UWidgetTree* OriginalWidgetTree = Cast<UWidgetTree>(Widget->GetOuter());

		if (OriginalWidgetTree != nullptr && UWidgetTree::TryMoveWidgetToNewTree(Widget, WidgetBlueprint->WidgetTree))
		{
			OriginalWidgetTree->SetFlags(RF_Transactional);
			OriginalWidgetTree->Modify();

			OriginalBP = OriginalWidgetTree->GetTypedOuter<UWidgetBlueprint>();
		}
	}

	TMap<FName, FString> ExportedSlotProperties;
	FWidgetBlueprintEditorUtils::ExportPropertiesToText(Widget->Slot, ExportedSlotProperties);
	const UClass* OldSlotClass = Widget->Slot ? Widget->Slot->GetClass() : nullptr;

	Widget->RemoveFromParent();

	if (OriginalBP != nullptr && OriginalBP != WidgetBlueprint)
	{
		OriginalBP->OnVariableRemoved(OriginalWidgetName);
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(OriginalBP);
	}

	UPanelSlot* NewSlot = nullptr;
	if (ChildIndex > -1)
	{
		NewSlot = NewParent->InsertChildAt(ChildIndex, Widget);
		ChildIndex = ChildIndex + 1;
	}
	else
	{
		NewSlot = NewParent->AddChild(Widget);
	}
	check(NewSlot);

	if (OriginalBP != nullptr && OriginalBP != WidgetBlueprint)
	{
		WidgetBlueprint->OnVariableAdded(Widget->GetFName());
	}

	// Import the old slot properties
	ImportPropertiesFromText(NewSlot, OldSlotClass, ExportedSlotProperties);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);

	return true;
}

bool UWidgetBlueprintEditorSubsystem::RemoveWidget(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, FText& OutErrorMessage)
{
	if (!WidgetBlueprint || !Widget)
	{
		OutErrorMessage = LOCTEXT("CantRemoveWidgetWithoutValidParameters", "A valid widget instance and widget blueprint is required to remove a widget.");
		return false;
	}

	UWidgetTree* WidgetTree = WidgetBlueprint->WidgetTree;
	if (!ensure(WidgetTree))
	{
		OutErrorMessage = LOCTEXT("CantRemoveWidgetWithInvalidWidgetTree", "Widget tree is invalid. Can't remove a widget without a widget tree");
		return false;
	}

	if (WidgetTree->FindWidget(Widget->GetFName()) != Widget)
	{
		OutErrorMessage = LOCTEXT("CantRemoveWidgetNotInBlueprint", "Widget not found in blueprint");
		return false;
	}

	FWidgetBlueprintEditorUtils::DeleteWidgets(WidgetBlueprint, { Widget }, FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently);
	return true;
}

FUMGWidgetInfo UWidgetBlueprintEditorSubsystem::RenameWidget(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, const FString& NewDisplayName)
{
	if (!WidgetBlueprint || !Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("RenameWidget: WidgetBlueprint and Widget are required."));
		return FUMGWidgetInfo();
	}

	if (!WidgetBlueprint->WidgetTree || WidgetBlueprint->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("RenameWidget: Widget does not belong to WidgetBlueprint. The passed widget must be in the widget blueprint's tree."));
		return FUMGWidgetInfo();
	}

	FText OutErrorMessage;
	if (!UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(WidgetBlueprint, Widget, FText::FromString(NewDisplayName), OutErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(OutErrorMessage.ToString());
		return FUMGWidgetInfo();
	}

	if (!UWidgetBlueprintEditorSubsystem::RenameWidgetInternal(WidgetBlueprint, Widget, NewDisplayName))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("RenameWidget: Failed to rename widget to '%s'."), *NewDisplayName));
		return FUMGWidgetInfo();
	}

	return UWidgetBlueprintEditorSubsystem::GetWidgetInfo(Widget, Widget->GetParent());
}

bool UWidgetBlueprintEditorSubsystem::RenameWidgetInternal(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, const FString& NewDisplayName)
{
	if (!WidgetBlueprint || !Widget)
	{
		return false;
	}

	const FName OldObjectName = Widget->GetFName();

	bool bRenamed = false;

	TSharedPtr<INameValidatorInterface> NameValidator = MakeShareable(new FKismetNameValidator(WidgetBlueprint, OldObjectName));

	const FName NewFName = Private::SanitizeWidgetName(NewDisplayName, Widget->GetFName());

	bool bBindWidget = false;
	if (UClass* ParentClass = WidgetBlueprint->ParentClass)
	{
		FObjectPropertyBase* ExistingProperty = CastField<FObjectPropertyBase>(ParentClass->FindPropertyByName(NewFName));
		bBindWidget = ExistingProperty && FWidgetBlueprintEditorUtils::IsBindWidgetProperty(ExistingProperty) && Widget->IsA(ExistingProperty->PropertyClass);
	}

	// NewName should be already validated. But one must make sure that NewTemplateName is also unique.
	const bool bUniqueNameForTemplate = (EValidatorResult::Ok == NameValidator->IsValid(NewFName) || bBindWidget);
	if (bUniqueNameForTemplate)
	{
		// Stringify the FNames
		const FString NewNameStr = NewFName.ToString();
		const FString OldNameStr = OldObjectName.ToString();

		const FScopedTransaction Transaction(LOCTEXT("RenameWidget", "Rename Widget"));

		// Rename Template
		WidgetBlueprint->Modify();
		Widget->Modify();

		WidgetBlueprint->OnVariableRenamed(OldObjectName, NewFName);

		FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);

		if (BlueprintEditor)
		{
			// Rename Preview before renaming the template widget so the preview widget can be found
			UWidget* WidgetPreview = BlueprintEditor->GetReferenceFromTemplate(Widget).GetPreview();
			if (WidgetPreview)
			{
				WidgetPreview->SetDisplayLabel(NewDisplayName);
				WidgetPreview->Rename(*NewNameStr);
			}

			if (!WidgetPreview || WidgetPreview != Widget)
			{
				// Find and update all variable references in the graph
				Widget->SetDisplayLabel(NewDisplayName);
				Widget->Rename(*NewNameStr);
			}
		}
		else
		{
			Widget->SetDisplayLabel(NewDisplayName);
			Widget->Rename(*NewNameStr);
		}
#if UE_HAS_WIDGET_GENERATED_BY_CLASS
		// When a widget gets renamed we need to check any existing blueprint getters that may be placed
		// in the graphs to fix up their state
		if (Widget->bIsVariable)
		{
			TArray<UEdGraph*> AllGraphs;
			WidgetBlueprint->GetAllGraphs(AllGraphs);

			for (const UEdGraph* CurrentGraph : AllGraphs)
			{
				TArray<UK2Node_Variable*> GraphNodes;
				CurrentGraph->GetNodesOfClass(GraphNodes);

				for (UK2Node_Variable* CurrentNode : GraphNodes)
				{
					UClass* SelfClass = WidgetBlueprint->GeneratedClass;
					UClass* VariableParent = CurrentNode->VariableReference.GetMemberParentClass(SelfClass);

					if (SelfClass == VariableParent)
					{
						// Reconstruct this node in order to give it orphan pins and invalidate any 
						// connections that will no longer be valid
						if (NewFName == CurrentNode->GetVarName())
						{
							UEdGraphPin* ValuePin = CurrentNode->GetValuePin();
							ValuePin->Modify();
							CurrentNode->Modify();

							// Make the old pin an orphan and add a new pin of the proper type
							UEdGraphPin* NewPin = CurrentNode->CreatePin(
								ValuePin->Direction,
								ValuePin->PinType.PinCategory,
								ValuePin->PinType.PinSubCategory,
								Widget->WidgetGeneratedByClass.Get(),	// This generated object is what needs to patched up
								NewFName
							);

							ValuePin->bOrphanedPin = true;
						}
					}
				}
			}
		}
#endif

		// Replace the Desired focus Widget name if it match the renamed widget
		FWidgetBlueprintEditorUtils::ReplaceDesiredFocus(WidgetBlueprint, OldObjectName, NewFName);

		// Find and update all binding references in the widget blueprint
		for (FDelegateEditorBinding& Binding : WidgetBlueprint->Bindings)
		{
			if (Binding.ObjectName == OldNameStr)
			{
				Binding.ObjectName = NewNameStr;
			}
		}

		// Update widget blueprint names
		for (UWidgetAnimation* WidgetAnimation : WidgetBlueprint->Animations)
		{
			for (FWidgetAnimationBinding& AnimBinding : WidgetAnimation->AnimationBindings)
			{
				if (AnimBinding.WidgetName == OldObjectName)
				{
					AnimBinding.WidgetName = NewFName;

					WidgetAnimation->MovieScene->Modify();

					if (AnimBinding.SlotWidgetName == NAME_None)
					{
						FMovieScenePossessable* Possessable = WidgetAnimation->MovieScene->FindPossessable(AnimBinding.AnimationGuid);
						if (Possessable)
						{
							Possessable->SetName(NewFName.ToString());
						}
					}
					else
					{
						break;
					}
				}
			}
		}

		// Update any explicit widget bindings.
		WidgetBlueprint->WidgetTree->ForEachWidget([OldObjectName, NewFName](UWidget* Widget) {
			if (Widget->Navigation)
			{
				Widget->Navigation->SetFlags(RF_Transactional);
				Widget->Navigation->Modify();
				Widget->Navigation->TryToRenameBinding(OldObjectName, NewFName);
			}
			});

		// If we use Components, make sure to remane the target.
		FUIComponentUtils::OnWidgetRenamed(BlueprintEditor, WidgetBlueprint, OldObjectName, NewFName);

		// Validate child blueprints and adjust variable names to avoid a potential name collision
		FBlueprintEditorUtils::ValidateBlueprintChildVariables(WidgetBlueprint, NewFName);

		// Update Variable References and
		// Update Event References to member variables
		// Must run before the compile: listeners of OnRenameVariableReferencesEvent move data keyed by the widget name,
		// and a compile can drop such data once the old name is no longer in the widget tree.
		FBlueprintEditorUtils::ReplaceVariableReferences(WidgetBlueprint, OldObjectName, NewFName);

		// Refresh references and flush editors
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);

		// Update graph references of omponent variable names ("ComponentName_WidgetName").
		// Must run after MarkBlueprintAsStructurallyModified to avoid BroadcastChanged() reverting changes.
		FUIComponentUtils::ReplaceComponentVariableReferences(WidgetBlueprint, OldObjectName, NewFName);

		bRenamed = true;
	}

	return bRenamed;
}

void UWidgetBlueprintEditorSubsystem::ToggleWidgetAsVariable(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, bool bIsVariable, bool bMarkBlueprintModified)
{
	if (!WidgetBlueprint || !Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("ToggleWidgetAsVariable: WidgetBlueprint and Widget are required."));
		return;
	}

	if (WidgetBlueprint->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("ToggleWidgetAsVariable: Widget '%s' does not belong to WidgetBlueprint '%s'. The passed widget must be in the widget blueprint's tree."), *GetNameSafe(Widget), *WidgetBlueprint->GetName()));
		return;
	}

	if (Widget->bIsVariable == bIsVariable)
	{
		return;
	}

	WidgetBlueprint->Modify();
	Widget->bIsVariable = bIsVariable;

	if (bMarkBlueprintModified)
	{
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	}
}

namespace UE::UMGEditor::Private
{
	bool IsParentClassPropertyName(UWidgetBlueprint* BP, FName WidgetName);
}

void UWidgetBlueprintEditorSubsystem::SetWidgetVariableCategory(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, const FString& Category)
{
	if (!WidgetBlueprint || !Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetWidgetVariableCategory: WidgetBlueprint and Widget are required."));
		return;
	}

	if (!WidgetBlueprint->WidgetTree || WidgetBlueprint->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetWidgetVariableCategory: Widget '%s' does not belong to WidgetBlueprint '%s'. The passed widget must be in the widget blueprint's tree."), *GetNameSafe(Widget), *WidgetBlueprint->GetName()));
		return;
	}

	// The compiler generates no variable for a widget bound to a parent class property, which keeps the parent's category.
	if (UE::UMGEditor::Private::IsParentClassPropertyName(WidgetBlueprint, Widget->GetFName()))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetWidgetVariableCategory: Widget '%s' binds to the property of the same name on parent class '%s', so its variable is that property and keeps the category the parent class gives it."),
			*Widget->GetName(), *GetNameSafe(WidgetBlueprint->ParentClass)));
		return;
	}

	const FString NewCategory = Category.TrimStartAndEnd();
	// The editor reads the category back as a name, and building a name longer than NAME_SIZE is a fatal error.
	if (NewCategory.Len() >= NAME_SIZE)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetWidgetVariableCategory: Category is %d characters long; a category can hold at most %d. Pass a shorter category."), NewCategory.Len(), NAME_SIZE - 1));
		return;
	}
	if (Widget->GetCategoryName().Equals(NewCategory, ESearchCase::CaseSensitive))
	{
		return;
	}

	const FScopedTransaction Transaction(LOCTEXT("SetWidgetVariableCategory", "Set Widget Variable Category"));
	WidgetBlueprint->Modify();
	Widget->Modify();
	// The widget blueprint compiler files the widget's variable under this category, or under the blueprint's name when it is empty.
	Widget->SetCategoryName(NewCategory);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
}

bool UWidgetBlueprintEditorSubsystem::BindToEventProperty(UWidgetBlueprint* WidgetBlueprint, FName EventName, FName PropertyName, UClass* PropertyClass, bool bShouldJumpToNode, FText& OutErrorMessage)
{
	if (!WidgetBlueprint)
	{
		OutErrorMessage = LOCTEXT("BindToEventProperty_NullBlueprint", "BindToEventProperty: WidgetBlueprint is required.");
		return false;
	}

	if (EventName.IsNone() || PropertyName.IsNone())
	{
		OutErrorMessage = LOCTEXT("BindToEventProperty_MissingNames", "BindToEventProperty: EventName and PropertyName are required.");
		return false;
	}

	if (!PropertyClass)
	{
		OutErrorMessage = LOCTEXT("BindToEventProperty_NullPropertyClass", "BindToEventProperty: a valid PropertyClass for the widget is required.");
		return false;
	}

	FObjectProperty* VariableProperty = FindFProperty<FObjectProperty>(WidgetBlueprint->SkeletonGeneratedClass, PropertyName);
	if (!VariableProperty)
	{
		OutErrorMessage = FText::Format(
			LOCTEXT("BindToEventProperty_VariableNotFound", "BindToEventProperty: Failed to find widget variable named '{0}' in widget blueprint '{1}'."),
			FText::FromName(PropertyName), FText::FromString(WidgetBlueprint->GetName()));
		return false;
	}

	if (const UK2Node_ComponentBoundEvent* ExistingNode = FKismetEditorUtilities::FindBoundEventForComponent(WidgetBlueprint, EventName, VariableProperty->GetFName()))
	{
		if (bShouldJumpToNode)
		{
			FKismetEditorUtilities::BringKismetToFocusAttentionOnObject(ExistingNode);
			return false;
		}

		OutErrorMessage = FText::Format(
			LOCTEXT("BindToEventProperty_AlreadyBound", "BindToEventProperty: The event '{0}' is already bound on widget '{1}' in widget blueprint '{2}'."),
			FText::FromName(EventName), FText::FromName(PropertyName), FText::FromString(WidgetBlueprint->GetName()));
		return false;
	}

	FMulticastDelegateProperty* DelegateProperty = FindFProperty<FMulticastDelegateProperty>(PropertyClass, EventName);
	if (!DelegateProperty)
	{
		OutErrorMessage = FText::Format(
			LOCTEXT("BindToEventProperty_DelegateNotFound", "BindToEventProperty: An event named '{0}' must exist on widget '{1}' in widget blueprint '{2}'."),
			FText::FromName(EventName), FText::FromName(PropertyName), FText::FromString(WidgetBlueprint->GetName()));
		return false;
	}

	FKismetEditorUtilities::CreateNewBoundEventForClass(PropertyClass, EventName, WidgetBlueprint, VariableProperty, bShouldJumpToNode);
	return true;
}

void UWidgetBlueprintEditorSubsystem::FixupWidgetBlueprintReferences(UWidgetBlueprint* WidgetBlueprint, UClass* OldClass, UClass* NewWidgetClass, FName VariableName)
{
	if (OldClass != NewWidgetClass)
	{
		TArray<UEdGraph*> AllGraphs;
		WidgetBlueprint->GetAllGraphs(AllGraphs);

		// Phase 1: Forward BFS from the variable's Get nodes.  Follow the widget
		// reference through reroutes and casts, retargeting function calls and
		// property accesses whose MemberParent / TargetType is the old class.
		TArray<UEdGraphPin*> Worklist;

		for (UEdGraph* Graph : AllGraphs)
		{
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				if (UK2Node_VariableGet* VarGet = Cast<UK2Node_VariableGet>(Node))
				{
					if (VarGet->VariableReference.IsSelfContext() && VarGet->GetVarName() == VariableName)
					{
						if (UEdGraphPin* ValuePin = VarGet->GetValuePin())
						{
							Worklist.Append(ValuePin->LinkedTo);
						}
					}
				}
			}
		}

		FText MissingReason;
		TSet<UEdGraphNode*> VisitedNodes;

		for (int32 WorkIdx = 0; WorkIdx < Worklist.Num(); ++WorkIdx)
		{
			UEdGraphNode* Node = Worklist[WorkIdx]->GetOwningNode();

			bool bAlreadyVisited = false;
			VisitedNodes.Add(Node, &bAlreadyVisited);
			if (bAlreadyVisited)
			{
				continue;
			}

			if (UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Node))
			{
				// Reroute — follow through.
				if (Knot->GetOutputPin())
				{
					Worklist.Append(Knot->GetOutputPin()->LinkedTo);
				}
			}
			else if (UK2Node_DynamicCast* CastNode = Cast<UK2Node_DynamicCast>(Node))
			{
				if (CastNode->TargetType == OldClass)
				{
					CastNode->TargetType = NewWidgetClass;
				}
				// Follow through the cast result — the value is the same widget.
				if (UEdGraphPin* CastResult = CastNode->GetCastResultPin())
				{
					Worklist.Append(CastResult->LinkedTo);
				}
			}
			else if (UK2Node_GetArrayItem* GetItem = Cast<UK2Node_GetArrayItem>(Node))
			{
				// Pure pass-through: array element retains the widget's type.
				if (UEdGraphPin* ResultPin = GetItem->GetResultPin())
				{
					Worklist.Append(ResultPin->LinkedTo);
				}
			}
			else if (UK2Node_Select* SelectNode = Cast<UK2Node_Select>(Node))
			{
				// The Select's return value is the same widget as the chosen option.
				if (UEdGraphPin* ReturnPin = SelectNode->GetReturnValuePin())
				{
					Worklist.Append(ReturnPin->LinkedTo);
				}
			}
			else if (Cast<UK2Node_StructMemberGet>(Node) != nullptr)
			{
				for (UEdGraphPin* Pin : Node->Pins)
				{
					if (Pin->Direction == EGPD_Output && Pin->PinType.PinSubCategoryObject.Get() == OldClass)
					{
						Worklist.Append(Pin->LinkedTo);
					}
				}
			}
			else if (UK2Node_CallFunction* CallNode = Cast<UK2Node_CallFunction>(Node))
			{
				if (CallNode->FunctionReference.GetMemberParentClass() == OldClass)
				{
					if (DoesFunctionExistInClass(NewWidgetClass, CallNode->GetTargetFunction(), MissingReason))
					{
						CallNode->FunctionReference.SetExternalMember(CallNode->FunctionReference.GetMemberName(), NewWidgetClass);
					}
					else
					{
						UE_LOGF(LogUMGEditor, Warning, "Invalid Widget Blueprint Reference: Function '%ls' on node '%ls' has no compatible counterpart on class '%ls': %ls",
							*CallNode->FunctionReference.GetMemberName().ToString(),
							*CallNode->GetNodeTitle(ENodeTitleType::ListView).ToString(),
							*NewWidgetClass->GetName(),
							*MissingReason.ToString());
					}
					MissingReason = FText::GetEmpty();
				}
			}
			else if (UK2Node_BaseMCDelegate* DelegateNode = Cast<UK2Node_BaseMCDelegate>(Node))
			{
				// Covers UK2Node_AddDelegate, CallDelegate, RemoveDelegate, ClearDelegate, AssignDelegate.
				if (DelegateNode->DelegateReference.GetMemberParentClass() == OldClass)
				{
					// Multicast delegate properties on a widget appear as FMulticastDelegateProperty,
					// so the property compatibility check is the right shape here.
					if (DoesPropertyExistInClass(NewWidgetClass, DelegateNode->GetProperty(), MissingReason))
					{
						DelegateNode->DelegateReference.SetExternalMember(DelegateNode->DelegateReference.GetMemberName(), NewWidgetClass);
					}
					else
					{
						UE_LOGF(LogUMGEditor, Warning, "Invalid Widget Blueprint Reference: Delegate '%ls' on node '%ls' has no compatible counterpart on class '%ls': %ls",
							*DelegateNode->DelegateReference.GetMemberName().ToString(),
							*DelegateNode->GetNodeTitle(ENodeTitleType::ListView).ToString(),
							*NewWidgetClass->GetName(),
							*MissingReason.ToString());
					}
					MissingReason = FText::GetEmpty();
				}
			}
			else if (UK2Node_Variable* VarNode = Cast<UK2Node_Variable>(Node))
			{
				if (!VarNode->VariableReference.IsSelfContext() &&
					!VarNode->VariableReference.IsLocalScope() &&
					VarNode->VariableReference.GetMemberParentClass() == OldClass)
				{
					if (DoesPropertyExistInClass(NewWidgetClass, VarNode->GetPropertyForVariable(), MissingReason))
					{
						VarNode->VariableReference.SetExternalMember(VarNode->VariableReference.GetMemberName(), NewWidgetClass);
					}
					else
					{
						UE_LOGF(LogUMGEditor, Warning, "Invalid Widget Blueprint Reference: Property '%ls' on node '%ls' has no compatible counterpart on class '%ls': %ls",
							*VarNode->VariableReference.GetMemberName().ToString(),
							*VarNode->GetNodeTitle(ENodeTitleType::ListView).ToString(),
							*NewWidgetClass->GetName(),
							*MissingReason.ToString());
					}
					MissingReason = FText::GetEmpty();
				}
			}
		}

		// Phase 2: Handle nodes that reference the variable by name rather than
		// through pin connections (no graph traversal needed).
		for (UEdGraph* Graph : AllGraphs)
		{
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				if (UK2Node_ComponentBoundEvent* EventNode = Cast<UK2Node_ComponentBoundEvent>(Node))
				{
					if (EventNode->ComponentPropertyName == VariableName && OldClass->IsChildOf(EventNode->DelegateOwnerClass))
					{
						if (DoesPropertyExistInClass(NewWidgetClass, EventNode->GetTargetDelegateProperty(), MissingReason))
						{
							EventNode->DelegateOwnerClass = NewWidgetClass;
						}
						else
						{
							UE_LOGF(LogUMGEditor, Warning, "Invalid Widget Blueprint Reference: Bound-event delegate '%ls' on node '%ls' has no compatible counterpart on class '%ls': %ls",
								*EventNode->DelegatePropertyName.ToString(),
								*EventNode->GetNodeTitle(ENodeTitleType::ListView).ToString(),
								*NewWidgetClass->GetName(),
								*MissingReason.ToString());

							// Clear out the name so that the event node doesn't attempt to attach to the new replacement widget
							EventNode->ComponentPropertyName = FName();
						}
						MissingReason = FText::GetEmpty();
					}
				}
				else if (UK2Node_CallFunctionOnMember* MemberCallNode = Cast<UK2Node_CallFunctionOnMember>(Node))
				{
					if (MemberCallNode->MemberVariableToCallOn.GetMemberName() == VariableName &&
						MemberCallNode->FunctionReference.GetMemberParentClass() == OldClass)
					{
						if (DoesFunctionExistInClass(NewWidgetClass, MemberCallNode->GetTargetFunction(), MissingReason))
						{
							MemberCallNode->FunctionReference.SetExternalMember(MemberCallNode->FunctionReference.GetMemberName(), NewWidgetClass);
						}
						else
						{
							UE_LOGF(LogUMGEditor, Warning, "Invalid Widget Blueprint Reference: Function '%ls' on node '%ls' has no compatible counterpart on class '%ls': %ls",
								*MemberCallNode->FunctionReference.GetMemberName().ToString(),
								*MemberCallNode->GetNodeTitle(ENodeTitleType::ListView).ToString(),
								*NewWidgetClass->GetName(),
								*MissingReason.ToString());
						}
						MissingReason = FText::GetEmpty();
					}
				}
			}
		}
	}

	FBlueprintEditorUtils::RefreshAllNodes(WidgetBlueprint);
}

bool UWidgetBlueprintEditorSubsystem::ReplaceWidgetsWithTemplateClass(UWidgetBlueprint* BP, TSet<UWidget*> Widgets, TSharedPtr<FWidgetTemplateClass> TemplateClass, FWidgetBlueprintEditorUtils::EReplaceWidgetNamingMethod NewWidgetNamingMethod)
{
	TMap<FName, FName> ReplacedWidgetMap;

	bool bReplacedAll = true;
	for (UWidget* Item : Widgets)
	{
		BP->WidgetTree->SetFlags(RF_Transactional);
		BP->WidgetTree->Modify();

		UWidget* WidgetToReplace = Item;

		// If replacing a panel widget, then it must not have children or the replacement must also be a panel widget
		if (UPanelWidget* ExistingPanel = Cast<UPanelWidget>(WidgetToReplace))
		{
			if (ExistingPanel->GetChildrenCount() > 0 && !TemplateClass->GetWidgetClass()->IsChildOf(UPanelWidget::StaticClass()))
			{
				bReplacedAll = false;
				continue;
			}

			// A single-child replacement cannot take over several children; moving them would never finish.
			const UPanelWidget* TemplatePanelCDO = Cast<UPanelWidget>(TemplateClass->GetWidgetClass()->GetDefaultObject());
			if (ExistingPanel->GetChildrenCount() > 1 && TemplatePanelCDO && !TemplatePanelCDO->CanHaveMultipleChildren())
			{
				bReplacedAll = false;
				continue;
			}
		}

		UWidget* NewReplacementWidget = TemplateClass->Create(BP->WidgetTree);
		if (!NewReplacementWidget)
		{
			// The template could not create a widget (e.g. abstract or deprecated class, or an asset that failed to load).
			bReplacedAll = false;
			continue;
		}

		TMap<FName, FString> ExportedProperties;
		FWidgetBlueprintEditorUtils::ExportPropertiesToText(WidgetToReplace, ExportedProperties);
		FWidgetBlueprintEditorUtils::ImportPropertiesFromText(NewReplacementWidget, ExportedProperties);

		WidgetToReplace->SetFlags(RF_Transactional);
		WidgetToReplace->Modify();

		const FName OriginalWidgetName = WidgetToReplace->GetFName();

		// Look if the Widget to replace is inside a NamedSlot.
		if (TScriptInterface<INamedSlotInterface> NamedSlotHost = FWidgetBlueprintEditorUtils::FindNamedSlotHostForContent(WidgetToReplace, BP->WidgetTree))
		{
			const bool bDidReplace = FWidgetBlueprintEditorUtils::ReplaceNamedSlotHostContent(WidgetToReplace, NamedSlotHost, NewReplacementWidget);
			if (!bDidReplace)
			{
				bReplacedAll = false;
				continue;
			}
		}
		else if (UPanelWidget* CurrentParent = WidgetToReplace->GetParent())
		{
			CurrentParent->SetFlags(RF_Transactional);
			CurrentParent->Modify();
			const bool bDidReplace = CurrentParent->ReplaceChild(WidgetToReplace, NewReplacementWidget);
			if (!bDidReplace)
			{
				bReplacedAll = false;
				continue;
			}
		}
		else if (WidgetToReplace == BP->WidgetTree->RootWidget)
		{
			BP->WidgetTree->RootWidget = NewReplacementWidget;
		}
		else
		{
			bReplacedAll = false;
			continue;
		}

		NewReplacementWidget->SetFlags(RF_Transactional);
		NewReplacementWidget->Modify();

		if (UPanelWidget* ExistingPanel = Cast<UPanelWidget>(WidgetToReplace))
		{
			if (UPanelWidget* NewReplacementPanelWidget = Cast<UPanelWidget>(NewReplacementWidget))
			{
				while (ExistingPanel->GetChildrenCount() > 0)
				{
					UWidget* Widget = ExistingPanel->GetChildAt(0);
					Widget->SetFlags(RF_Transactional);
					Widget->Modify();

					// Preserve the child's slot properties as text so any properties shared with
					// the new slot type carry over. Properties unique to the old slot type are
					// silently dropped during import - that's the "as much as possible" semantic.
					TMap<FName, FString> ExportedSlotProperties;
					const UClass* OldSlotClass = Widget->Slot ? Widget->Slot->GetClass() : nullptr;
					if (Widget->Slot)
					{
						FWidgetBlueprintEditorUtils::ExportPropertiesToText(Widget->Slot, ExportedSlotProperties);
					}

					UPanelSlot* NewSlot = NewReplacementPanelWidget->AddChild(Widget);
					if (!NewSlot)
					{
						// The child stayed in the old panel; stop rather than retry it forever.
						bReplacedAll = false;
						break;
					}
					if (ExportedSlotProperties.Num() > 0)
					{
						ImportPropertiesFromText(NewSlot, OldSlotClass, ExportedSlotProperties);
					}
				}
			}
		}

		// We need to check before replacing because the Widget might be deleted, reseting the DesiredFocus
		const bool bReplacingDesiredFocus = FWidgetBlueprintEditorUtils::IsDesiredFocusWidget(BP, WidgetToReplace);

		FString ReplaceName = WidgetToReplace->GetName();
		const bool bCanKeepName = (NewWidgetNamingMethod == FWidgetBlueprintEditorUtils::EReplaceWidgetNamingMethod::MaintainNameAndReferencesForUnmatchingClass) ||
			(!WidgetToReplace->IsGeneratedName() && NewWidgetNamingMethod == FWidgetBlueprintEditorUtils::EReplaceWidgetNamingMethod::MaintainNameAndReferences
				&& ((WidgetToReplace->IsA<UPanelWidget>() && NewReplacementWidget->IsA<UPanelWidget>())
					|| WidgetToReplace->IsA(NewReplacementWidget->GetClass())
					|| NewReplacementWidget->IsA(WidgetToReplace->GetClass())));

		// Rename the removed widget to the transient package so that it doesn't conflict with the new widget if we try to keep the same name.
		FName TrashName = MakeUniqueObjectName(GetTransientPackage(), WidgetToReplace->GetClass(), *FString::Printf(TEXT("TRASH_%s"), *WidgetToReplace->GetName()));
		WidgetToReplace->Rename(*TrashName.ToString(), GetTransientPackage());

		// Rename the new Widget to maintain the current name if it's not a generic name
		if (NewWidgetNamingMethod == FWidgetBlueprintEditorUtils::EReplaceWidgetNamingMethod::MaintainNameAndReferences || NewWidgetNamingMethod == FWidgetBlueprintEditorUtils::EReplaceWidgetNamingMethod::MaintainNameAndReferencesForUnmatchingClass)
		{
			if (bCanKeepName)
			{
				ReplaceName = FWidgetBlueprintEditorUtils::FindNextValidName(BP->WidgetTree, ReplaceName);
				NewReplacementWidget->Rename(*ReplaceName, BP->WidgetTree);
			}

			// Preserve references to the widget if we haven't kept the same name
			if (OriginalWidgetName != NewReplacementWidget->GetFName())
			{
				BP->OnVariableRenamed(OriginalWidgetName, NewReplacementWidget->GetFName());
			}

			// Even if the name hasn't changed, we need to replace references since the type might have changed
			ReplacedWidgetMap.Add(OriginalWidgetName, NewReplacementWidget->GetFName());
		}
		else if (NewReplacementWidget->GetFName() != OriginalWidgetName)
		{
			BP->OnVariableRemoved(OriginalWidgetName);
			BP->OnVariableAdded(NewReplacementWidget->GetFName());
		}

		// Delete the widget that has been replaced
		FWidgetBlueprintEditorUtils::DeleteWidgets(BP, { Item }, FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently);

		if (bReplacingDesiredFocus)
		{
			FWidgetBlueprintEditorUtils::SetDesiredFocus(BP, NewReplacementWidget->GetFName());
		}
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);

	for (const TPair<FName, FName>& RenamedWidgets : ReplacedWidgetMap)
	{
		FBlueprintEditorUtils::ReplaceVariableReferences(BP, RenamedWidgets.Key, RenamedWidgets.Value);
	}

	return bReplacedAll;
}

bool UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(UWidgetBlueprint* WidgetBlueprint, UWidget* TemplateWidget, const FText& NewName, FText& OutErrorMessage)
{
	if (NewName.IsEmptyOrWhitespace())
	{
		OutErrorMessage = LOCTEXT("EmptyWidgetName", "Empty Widget Name");
		return false;
	}

	const FString& NewNameString = NewName.ToString();

	if (NewNameString.Len() >= NAME_SIZE)
	{
		OutErrorMessage = LOCTEXT("WidgetNameTooLong", "Widget Name is Too Long");
		return false;
	}

	if (!TemplateWidget)
	{
		// In certain situations, the template might be lost due to mid recompile with focus lost on the rename box at
		// during a strange moment.
		return false;
	}

	// Slug the new name down to a valid object name
	const FName NewNameSlug = Private::SanitizeWidgetName(NewNameString, TemplateWidget->GetFName());

	UWidget* ExistingTemplate = WidgetBlueprint->WidgetTree->FindWidget(NewNameSlug);

	bool bIsSameWidget = false;
	if (ExistingTemplate != nullptr)
	{
		if (TemplateWidget != ExistingTemplate)
		{
			OutErrorMessage = LOCTEXT("ExistingWidgetName", "Existing Widget Name");
			return false;
		}
		else
		{
			bIsSameWidget = true;
		}
	}
	else
	{
		FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);
		UWidget* PreviewWidget = Private::GetPreviewWidgetFromTemplate(BlueprintEditor, TemplateWidget);

		// Not an existing widget in the tree BUT it still mustn't create a UObject name clash
		if (PreviewWidget)
		{
			// Dummy rename with flag REN_Test returns if rename is possible
			if (!PreviewWidget->Rename(*NewNameSlug.ToString(), nullptr, REN_Test))
			{
				OutErrorMessage = LOCTEXT("ExistingObjectName", "Existing Object Name");
				return false;
			}
		}
		UWidget* RenamedTemplateWidget = TemplateWidget;
		// Dummy rename with flag REN_Test returns if rename is possible
		if (!RenamedTemplateWidget->Rename(*NewNameSlug.ToString(), nullptr, REN_Test))
		{
			OutErrorMessage = LOCTEXT("ExistingObjectName", "Existing Object Name");
			return false;
		}
	}

	UClass* ParentClass = WidgetBlueprint->ParentClass;
	if (ParentClass)
	{
		FObjectPropertyBase* Property = CastField<FObjectPropertyBase>(ParentClass->FindPropertyByName(NewNameSlug));
		if (Property && FWidgetBlueprintEditorUtils::IsBindWidgetProperty(Property))
		{
			if (!TemplateWidget->IsA(Property->PropertyClass))
			{
				OutErrorMessage = FText::Format(LOCTEXT("WidgetBindingOfWrongType", "Widget Binding is not type {0}"), Property->PropertyClass->GetDisplayNameText());
				return false;
			}
			return true;
		}
	}

	FKismetNameValidator Validator(WidgetBlueprint);

	// For variable comparison, use the slug
	EValidatorResult ValidatorResult = Validator.IsValid(NewNameSlug);

	if (ValidatorResult != EValidatorResult::Ok)
	{
		if (bIsSameWidget && (ValidatorResult == EValidatorResult::AlreadyInUse || ValidatorResult == EValidatorResult::ExistingName))
		{
			// Continue successfully
		}
		else
		{
			OutErrorMessage = INameValidatorInterface::GetErrorText(NewNameString, ValidatorResult);
			return false;
		}
	}

	return true;
}

bool UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(UWidgetBlueprint* WidgetBlueprint, UWidget* WidgetToReplace, TSubclassOf<UWidget> TemplateClass, FText& OutErrorMessage)
{
	if (!WidgetBlueprint || !WidgetToReplace || !TemplateClass)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithTemplate_InvalidParams", "WidgetBlueprint, WidgetToReplace, and TemplateClass must all be valid.");
		return false;
	}

	UWidgetTree* WidgetTree = WidgetBlueprint->WidgetTree;
	if (!WidgetTree || WidgetTree->FindWidget(WidgetToReplace->GetFName()) != WidgetToReplace)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithTemplate_NotInTree", "Widget to replace is not in the blueprint's widget tree.");
		return false;
	}

	// Check circular references using the template class CDO
	UUserWidget* TemplateCDO = Cast<UUserWidget>(TemplateClass->GetDefaultObject());
	if (TemplateCDO && !WidgetBlueprint->IsWidgetFreeFromCircularReferences(TemplateCDO))
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithTemplate_CircularRef", "Template blueprint would create a circular reference.");
		return false;
	}

	UClass* OldClass = WidgetToReplace->GetClass();
	const FName OriginalName = WidgetToReplace->GetFName();

	// BindWidget contract: if a property up the parent class chain is bound to this widget by
	// name (UPROPERTY meta=(BindWidget) / BindWidgetOptional), the new class must satisfy that
	// property's declared widget class — otherwise the binding will be invalid as soon as the
	// blueprint compiles. FindPropertyByName walks ancestors, so checking from ParentClass
	// covers BindWidget declared on any C++ ancestor or intermediate widget blueprint.
	if (UClass* ParentClass = WidgetBlueprint->ParentClass)
	{
		if (FObjectPropertyBase* BindProperty = CastField<FObjectPropertyBase>(ParentClass->FindPropertyByName(OriginalName)))
		{
			if (FWidgetBlueprintEditorUtils::IsBindWidgetProperty(BindProperty)
				&& BindProperty->PropertyClass
				&& !TemplateClass->IsChildOf(BindProperty->PropertyClass))
			{
				OutErrorMessage = FText::Format(
					LOCTEXT("ReplaceWidgetWithTemplate_BindWidgetMismatch",
						"Cannot replace widget '{0}': it is bound to a BindWidget property declared as '{1}', and the new class '{2}' is not a subclass of that type."),
					FText::FromName(OriginalName),
					FText::FromString(BindProperty->PropertyClass->GetName()),
					FText::FromString(TemplateClass->GetName()));
				return false;
			}
		}
	}

	const bool bCanWidgetHaveBlueprintReferences = WidgetToReplace->bIsVariable;
	TSharedPtr<FWidgetTemplateClass> Template = MakeShared<FWidgetTemplateClass>(TemplateClass);

	if (!ReplaceWidgetsWithTemplateClass(WidgetBlueprint, { WidgetToReplace }, Template, FWidgetBlueprintEditorUtils::EReplaceWidgetNamingMethod::MaintainNameAndReferencesForUnmatchingClass))
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithTemplate_InnerFailed", "Replacement could not be performed (the widget could not be re-parented in the tree).");
		return false;
	}

	if (bCanWidgetHaveBlueprintReferences)
	{
		FixupWidgetBlueprintReferences(WidgetBlueprint, OldClass, TemplateClass, OriginalName);
	}
	return true;
}

void UWidgetBlueprintEditorSubsystem::RemoveTransientWidgetFromTree(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget)
{
	WidgetBlueprint->WidgetTree->SetFlags(RF_Transactional);
	WidgetBlueprint->WidgetTree->Modify();
	WidgetBlueprint->WidgetTree->RemoveWidget(Widget);
	if (Widget->GetOutermost() != GetTransientPackage())
	{
		Widget->SetFlags(RF_NoFlags);
		Widget->Rename(nullptr, GetTransientPackage());
	}
}

UWidget* UWidgetBlueprintEditorSubsystem::AddUIComponent(UWidgetBlueprint* WidgetBlueprint, UClass* ComponentClass, FName WidgetName, FText& OutErrorMessage)
{
	if (!WidgetBlueprint || !ComponentClass || WidgetName.IsNone())
	{
		OutErrorMessage = LOCTEXT("UIComponentRequiresValidParams", "A valid widget blueprint, component class, and widget name are required.");
		return nullptr;
	}

	FWidgetBlueprintEditor* EditorRaw = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);
	return FUIComponentUtils::AddComponent(EditorRaw, WidgetBlueprint, ComponentClass, WidgetName, OutErrorMessage);
}

bool UWidgetBlueprintEditorSubsystem::RemoveUIComponent(UWidgetBlueprint* WidgetBlueprint, UClass* ComponentClass, FName WidgetName, FText& OutErrorMessage)
{
	if (!WidgetBlueprint || !ComponentClass || WidgetName.IsNone())
	{
		OutErrorMessage = LOCTEXT("UIComponentRequiresValidParams", "A valid widget blueprint, component class, and widget name are required.");
		return false;
	}

	FWidgetBlueprintEditor* EditorRaw = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);
	return FUIComponentUtils::RemoveComponent(EditorRaw, WidgetBlueprint, ComponentClass, WidgetName, OutErrorMessage);
}

bool UWidgetBlueprintEditorSubsystem::MoveUIComponent(UWidgetBlueprint* WidgetBlueprint, UClass* ComponentClassToMove, UClass* RelativeToComponentClass, FName WidgetName, bool bMoveAfter, FText& OutErrorMessage)
{
	if (!WidgetBlueprint || !ComponentClassToMove || !RelativeToComponentClass || WidgetName.IsNone())
	{
		OutErrorMessage = LOCTEXT("MoveUIComponentRequiresBothClasses", "A valid widget blueprint, both component classes, and a widget name are required.");
		return false;
	}

	FWidgetBlueprintEditor* EditorRaw = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);
	return FUIComponentUtils::MoveComponent(EditorRaw, WidgetBlueprint, ComponentClassToMove, RelativeToComponentClass, WidgetName, bMoveAfter, OutErrorMessage);
}

namespace UE::UMGEditor::Private
{
	/** Raises a script error and returns false unless Widgets is non-empty and every widget belongs to WidgetBlueprint. */
	bool ValidateClipboardWidgets(UWidgetBlueprint* WidgetBlueprint, const TArray<UWidget*>& Widgets, const TCHAR* FunctionName)
	{
		if (Widgets.IsEmpty())
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: Widgets is empty."), FunctionName));
			return false;
		}

		for (const UWidget* Widget : Widgets)
		{
			if (!Widget || !WidgetBlueprint->WidgetTree || WidgetBlueprint->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
			{
				UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: Widget '%s' does not belong to WidgetBlueprint."), FunctionName, Widget ? *Widget->GetName() : TEXT("None")));
				return false;
			}
		}
		return true;
	}

	/** False when a clipboard extension refuses pastes into Widget. FWidgetBlueprintEditorUtils::CanPasteWidgetsExtension asks the same, but needs widget references from an open editor. */
	bool DoClipboardExtensionsAcceptPaste(const UWidget* Widget)
	{
		IUMGEditorModule& EditorModule = FModuleManager::LoadModuleChecked<IUMGEditorModule>("UMGEditor");
		for (const TSharedPtr<IClipboardExtension>& ClipboardExtension : EditorModule.GetClipboardExtensibilityManager()->GetExtensions())
		{
			if (ClipboardExtension.IsValid() && !ClipboardExtension->CanWidgetAcceptPaste(Widget))
			{
				return false;
			}
		}
		return true;
	}

	/** Asks before a paste erases the content of a single child parent or a named slot. True when the user cancels. */
	bool DisplayPasteWarningAndEarlyExit()
	{
		const FText DeleteConfirmationPrompt = LOCTEXT("DeleteConfirmationPrompt", "Pasting in a single-slot widget will erase its content. Do you wish to proceed?");
		const FText DeleteConfirmationTitle = LOCTEXT("DeleteConfirmationTitle", "Delete widget");

		// Warn the user that this may result in data loss
		FSuppressableWarningDialog::FSetupInfo Info(DeleteConfirmationPrompt, DeleteConfirmationTitle, TEXT("Paste_Warning"));
		Info.ConfirmText = LOCTEXT("DeleteConfirmation_Yes", "Yes");
		Info.CancelText = LOCTEXT("DeleteConfirmation_No", "No");

		FSuppressableWarningDialog DeleteChildWidgetWarningDialog(Info);
		return DeleteChildWidgetWarningDialog.ShowModal() == FSuppressableWarningDialog::Cancel;
	}

	/** Exports TemplateWidgets with their children; a widget whose parent is also listed is exported once, with that parent. */
	FString ExportWidgetsWithChildren(const TSet<UWidget*>& TemplateWidgets)
	{
		TArray<UWidget*> FinalWidgets;

		// Pair down copied widgets to the legitimate root widgets, if they're parent is not already
		// in the set we're planning to copy, then keep them in the list, otherwise remove widgets that
		// will already be handled when their parent copies into the array.
		for ( UWidget* TemplateWidget : TemplateWidgets )
		{
			bool bFoundParent = false;

			// See if the widget already has a parent in the set we're copying.
			for ( UWidget* PossibleParent : TemplateWidgets )
			{
				if ( PossibleParent != TemplateWidget )
				{
					if ( TemplateWidget->IsChildOf(PossibleParent) )
					{
						bFoundParent = true;
						break;
					}
				}
			}

			if ( !bFoundParent )
			{
				FinalWidgets.Add(TemplateWidget);
				UWidgetTree::GetChildWidgets(TemplateWidget, FinalWidgets);
			}
		}

		FString ExportedText;
		FWidgetBlueprintEditorUtils::ExportWidgetsToText(FinalWidgets, /*out*/ ExportedText);
		return ExportedText;
	}
} // namespace UE::UMGEditor::Private

bool UWidgetBlueprintEditorSubsystem::CopyWidgets(UWidgetBlueprint* WidgetBlueprint, const TArray<UWidget*>& Widgets)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CopyWidgets: WidgetBlueprint is required."));
		return false;
	}

	if (!UE::UMGEditor::Private::ValidateClipboardWidgets(WidgetBlueprint, Widgets, TEXT("CopyWidgets")))
	{
		return false;
	}

	FPlatformApplicationMisc::ClipboardCopy(*UE::UMGEditor::Private::ExportWidgetsWithChildren(TSet<UWidget*>(Widgets)));
	return true;
}

TArray<UWidget*> UWidgetBlueprintEditorSubsystem::PasteWidgets(UWidgetBlueprint* WidgetBlueprint, UWidget* ParentWidget, FName SlotName, FVector2D PasteLocation)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("PasteWidgets: WidgetBlueprint is required."));
		return TArray<UWidget*>();
	}

	if (ParentWidget && !UE::UMGEditor::Private::ValidateClipboardWidgets(WidgetBlueprint, { ParentWidget }, TEXT("PasteWidgets")))
	{
		return TArray<UWidget*>();
	}

	if (!SlotName.IsNone())
	{
		TArray<FName> SlotNames;
		if (ParentWidget)
		{
			if (const INamedSlotInterface* NamedSlotHost = Cast<INamedSlotInterface>(ParentWidget))
			{
				NamedSlotHost->GetSlotNames(SlotNames);
			}
		}
		else
		{
			SlotNames = WidgetBlueprint->GetInheritedAvailableNamedSlots();
		}

		if (!SlotNames.Contains(SlotName))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("PasteWidgets: '%s' has no named slot '%s'."),
				ParentWidget ? *ParentWidget->GetName() : *WidgetBlueprint->GetName(), *SlotName.ToString()));
			return TArray<UWidget*>();
		}
	}

	if (ParentWidget && !UE::UMGEditor::Private::DoClipboardExtensionsAcceptPaste(ParentWidget))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("PasteWidgets: '%s' does not accept pasted widgets."), *ParentWidget->GetName()));
		return TArray<UWidget*>();
	}

	FScopedTransaction Transaction(FGenericCommands::Get().Paste->GetDescription());

	FString TextToImport;
	FPlatformApplicationMisc::ClipboardPaste(TextToImport);

	bool bTransactionSuccessful = true;
	FText ErrorMessage;
	TArray<UWidget*> PastedWidgets = PasteWidgetsInternal(::Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint), WidgetBlueprint, TextToImport, ParentWidget, SlotName, PasteLocation, /*bForceSibling*/ false, bTransactionSuccessful, ErrorMessage);
	if (!bTransactionSuccessful)
	{
		Transaction.Cancel();
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("PasteWidgets: %s"), *ErrorMessage.ToString()));
	}
	return PastedWidgets;
}

TArray<UWidget*> UWidgetBlueprintEditorSubsystem::DuplicateWidgets(UWidgetBlueprint* WidgetBlueprint, const TArray<UWidget*>& Widgets)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("DuplicateWidgets: WidgetBlueprint is required."));
		return TArray<UWidget*>();
	}

	if (!UE::UMGEditor::Private::ValidateClipboardWidgets(WidgetBlueprint, Widgets, TEXT("DuplicateWidgets")))
	{
		return TArray<UWidget*>();
	}

	const FString ExportedText = UE::UMGEditor::Private::ExportWidgetsWithChildren(TSet<UWidget*>(Widgets));

	FScopedTransaction Transaction(FGenericCommands::Get().Duplicate->GetDescription());

	bool bTransactionSuccessful = true;
	FText ErrorMessage;
	TArray<UWidget*> DuplicatedWidgets = PasteWidgetsInternal(::Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint), WidgetBlueprint, ExportedText, Widgets[0], NAME_None, FVector2D::ZeroVector, /*bForceSibling*/ true, bTransactionSuccessful, ErrorMessage);
	if (!bTransactionSuccessful)
	{
		Transaction.Cancel();
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("DuplicateWidgets: %s"), *ErrorMessage.ToString()));
	}
	return DuplicatedWidgets;
}

TArray<UWidget*> UWidgetBlueprintEditorSubsystem::PasteWidgetsInternal(FWidgetBlueprintEditor* BlueprintEditor, UWidgetBlueprint* BP, const FString& TextToImport, UWidget* ParentWidgetTemplate, FName SlotName, FVector2D PasteLocation, bool bForceSibling, bool& bTransactionSuccessful, FText& OutErrorMessage)
{
	// Automation tests, AI tool calls and unattended scripts cannot answer a prompt.
	const bool bInteractive = !FApp::IsUnattended() && !UE::IsRunningUnattendedScript();

	// Do an intial text processing to make sure we have any widgets to paste
	UPackage* TempPackage = nullptr;
	FWidgetObjectTextFactory Factory = FWidgetBlueprintEditorUtils::ProcessImportedText(BP, TextToImport, TempPackage);
	TGCObjectScopeGuard<UPackage> TempPackageGCGuard(TempPackage);
	const bool bHasPastedWidget = Factory.NewWidgetMap.Num() > 0;

	// Ignore an empty set of widget paste data.
	if (!bHasPastedWidget)
	{
		OutErrorMessage = LOCTEXT("PasteWidgets_NoWidgets", "The clipboard has no widgets to paste.");
		bTransactionSuccessful = false;
		return TArray<UWidget*>();
	}

	TArray<UWidget*> RootPasteWidgets;
	TMap<FName, UWidgetSlotPair*> PastedExtraSlotData;
	TSet<UWidget*> PastedWidgets;

	auto ImportWidgets = [&]()
	{
		FWidgetBlueprintEditorUtils::ImportWidgetsFromText(BP, TextToImport, /*out*/ PastedWidgets, /*out*/ PastedExtraSlotData);

		for (UWidget* NewWidget : PastedWidgets)
		{
			BP->OnVariableAdded(NewWidget->GetFName());
			// Widgets with a null parent mean that they were the root most widget of their selection set when
			// they were copied and thus we need to paste only the root most widgets.  All their children will be added
			// automatically.
			if (NewWidget->GetParent() == nullptr)
			{
				// Check to see if this widget is content of another widget holding it in a named slot.
				bool bIsNamedSlot = false;
				for (UWidget* ContainerWidget : PastedWidgets)
				{
					if (INamedSlotInterface* NamedSlotContainer = Cast<INamedSlotInterface>(ContainerWidget))
					{
						if (NamedSlotContainer->ContainsContent(NewWidget))
						{
							bIsNamedSlot = true;
							break;
						}
					}
				}

				// It's a Root widget only if it's not not in a named slot.
				if (!bIsNamedSlot)
				{
					RootPasteWidgets.Add(NewWidget);
				}
			}
		}
	};

	// If we're pasting into a content widget of the same type, treat it as a sibling duplication
	UWidget* FirstPastedWidget = Factory.NewWidgetMap.CreateIterator()->Value;
	if (FirstPastedWidget->IsA(UContentWidget::StaticClass()) &&
		ParentWidgetTemplate &&
		FirstPastedWidget->GetClass() == ParentWidgetTemplate->GetClass())
	{
		UPanelWidget* TargetParentWidget = ParentWidgetTemplate->GetParent();
		if (TargetParentWidget && TargetParentWidget->CanAddMoreChildren())
		{
			bForceSibling = true;
		}
	}

	if ( SlotName == NAME_None )
	{
		UPanelWidget* ParentWidget = nullptr;
		int32 IndexToInsert = INDEX_NONE;

		if ( ParentWidgetTemplate )
		{
			ParentWidget = Cast<UPanelWidget>(ParentWidgetTemplate);

			// If the widget isn't a panel or we just really want it to be a sibling (ie. when duplicating), we'll try it's parent to see if the pasted widget can be a sibling (and get its index to insert at)
			if ( bForceSibling || !ParentWidget )
			{
				ParentWidget = ParentWidgetTemplate->GetParent();
				if (ParentWidget && ParentWidget->CanHaveMultipleChildren())
				{
					IndexToInsert = ParentWidget->GetChildIndex(ParentWidgetTemplate) + 1;
				}
			}
		}

		if ( !ParentWidget )
		{
			// If we already have a root widget, then we can't replace the root.
			if ( BP->WidgetTree->RootWidget )
			{
				OutErrorMessage = LOCTEXT("PasteWidgets_RootExists", "The widget tree already has a root widget. Paste into a panel or next to a widget instead.");
				bTransactionSuccessful = false;
				return TArray<UWidget*>();
			}
		}

		if ( ParentWidget )
		{
			// If parent widget can only have one child and that slot is already occupied, we will remove its contents so the pasted widgets can be inserted in their place
			UWidget* ChildWidgetToDelete = nullptr;
			if (!ParentWidget->CanHaveMultipleChildren() && ParentWidget->GetChildrenCount() > 0)
			{
				// We do not Remove child if there is nothing to paste.
				if ( bHasPastedWidget )
				{
					if (!bInteractive)
					{
						OutErrorMessage = FText::Format(LOCTEXT("PasteWidgets_SingleChildOccupied", "'{0}' can hold only one child and already has '{1}'."),
							FText::FromName(ParentWidget->GetFName()), FText::FromName(ParentWidget->GetChildAt(0)->GetFName()));
						bTransactionSuccessful = false;
						return TArray<UWidget*>();
					}

					if (UE::UMGEditor::Private::DisplayPasteWarningAndEarlyExit())
					{
						OutErrorMessage = LOCTEXT("PasteWidgets_Canceled", "The paste was canceled.");
						bTransactionSuccessful = false;
						return TArray<UWidget*>();
					}

					// Delete the singular child
					ChildWidgetToDelete = ParentWidget->GetAllChildren()[0];
					ChildWidgetToDelete->SetFlags(RF_Transactional);
					ChildWidgetToDelete->Modify();

					ParentWidget->SetFlags(RF_Transactional);
					ParentWidget->Modify();
					ParentWidget->RemoveChild(ChildWidgetToDelete);
				}
			}

			if (ChildWidgetToDelete)
			{
				FWidgetBlueprintEditorUtils::DeleteWidgets(BP, { ChildWidgetToDelete }, FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently);
			}
		}

		ImportWidgets();

		// If there isn't a root widget and we're copying multiple root widgets, then we need to add a container root
		// to hold the pasted data since multiple root widgets isn't permitted.
		if (!ParentWidget && RootPasteWidgets.Num() > 1)
		{
			ParentWidget = BP->WidgetTree->ConstructWidget<UCanvasPanel>(UCanvasPanel::StaticClass());
			BP->WidgetTree->Modify();
			BP->WidgetTree->RootWidget = ParentWidget;
			BP->OnVariableAdded(ParentWidget->GetFName());
		}

		if (ParentWidget)
		{

			// A bit of a hack, but we can look at the widget's slot properties to determine if it is a canvas slot. If so, we'll try and maintain the relative positions
			bool bShouldReproduceOffsets = true;
			static const FName LayoutDataLabel = FName(TEXT("LayoutData"));
			for (TPair<FName, UWidgetSlotPair*>  SlotData : PastedExtraSlotData)
			{
				UWidgetSlotPair* SlotDataPair = SlotData.Value;
				TMap<FName, FString> SlotProperties;
				SlotDataPair->GetSlotProperties(SlotProperties);
				if (!SlotProperties.Contains(LayoutDataLabel))
				{
					bShouldReproduceOffsets = false;
					break;
				}
			}

			FVector2D FirstWidgetPosition = FVector2D::ZeroVector;
			ParentWidget->Modify();
			for ( UWidget* NewWidget : RootPasteWidgets )
			{
				UPanelSlot* Slot;
				if ( IndexToInsert == INDEX_NONE )
				{
					Slot = ParentWidget->AddChild(NewWidget);
				}
				else
				{
					Slot = ParentWidget->InsertChildAt(IndexToInsert, NewWidget);
				}
				
				if ( Slot )
				{
					if ( UWidgetSlotPair* OldSlotData = PastedExtraSlotData.FindRef(NewWidget->GetFName()) )
					{
						TMap<FName, FString> OldSlotProperties;
						OldSlotData->GetSlotProperties(OldSlotProperties);
						FWidgetBlueprintEditorUtils::ImportPropertiesFromText(Slot, OldSlotProperties);

						// Cache the initial position of the first widget so we can calculate offsets for additional widgets
						if (NewWidget == RootPasteWidgets[0])
						{
							if (UCanvasPanelSlot* FirstCanvasSlot = Cast<UCanvasPanelSlot>(Slot))
							{
								FirstWidgetPosition = FirstCanvasSlot->GetPosition();
							}
						}
					}

					FWidgetReference WidgetRef;
					if (BlueprintEditor)
					{
						BlueprintEditor->RefreshPreview();
						WidgetRef = BlueprintEditor->GetReferenceFromTemplate(NewWidget);
					}

					if (WidgetRef.IsValid())
					{
						UPanelSlot* PreviewSlot = WidgetRef.GetPreview()->Slot;
						UPanelSlot* TemplateSlot = WidgetRef.GetTemplate()->Slot;

						if ( UCanvasPanelSlot* CanvasSlot = Cast<UCanvasPanelSlot>(PreviewSlot) )
						{
							FVector2D PasteOffset = FVector2D(0, 0);
							if (bShouldReproduceOffsets)
							{
								PasteOffset = CanvasSlot->GetPosition()- FirstWidgetPosition;
							}

							if (UCanvasPanel* Canvas = Cast<UCanvasPanel>(CanvasSlot->Parent))
							{
								Canvas->TakeWidget(); // Generate the underlying widget so redoing the layout below works.
							}

							CanvasSlot->SaveBaseLayout();
							CanvasSlot->SetDesiredPosition(PasteLocation + PasteOffset);
							CanvasSlot->RebaseLayout();
						}

						TMap<FName, FString> SlotProperties;
						FWidgetBlueprintEditorUtils::ExportPropertiesToText(PreviewSlot, SlotProperties);
						FWidgetBlueprintEditorUtils::ImportPropertiesFromText(TemplateSlot, SlotProperties);
					}
					else if (UCanvasPanelSlot* CanvasSlot = Cast<UCanvasPanelSlot>(Slot))
					{
						// Without a preview there is no canvas layout to rebase against, so PasteLocation is the slot position.
						CanvasSlot->SetPosition(PasteLocation + (bShouldReproduceOffsets ? CanvasSlot->GetPosition() - FirstWidgetPosition : FVector2D::ZeroVector));
					}
				}
			}

			FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
		}
		else
		{
			check(RootPasteWidgets.Num() == 1);
			// If we've arrived here, we must be creating the root widget from paste data, and there can only be
			// one item in the paste data by now.
			BP->WidgetTree->Modify();

			if (RootPasteWidgets.Num() > 0)
			{
				BP->WidgetTree->RootWidget = RootPasteWidgets[0];
			}

			FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
		}
	}
	else
	{
		const INamedSlotInterface* SlotHost = ParentWidgetTemplate ? Cast<INamedSlotInterface>(ParentWidgetTemplate) : BP->WidgetTree.Get();
		UWidget* SlotContentToDelete = SlotHost ? SlotHost->GetContentForSlot(SlotName) : nullptr;
		if (SlotContentToDelete)
		{
			if (!bInteractive)
			{
				OutErrorMessage = FText::Format(LOCTEXT("PasteWidgets_NamedSlotOccupied", "Named slot '{0}' of '{1}' already has '{2}'."),
					FText::FromName(SlotName), FText::FromString(ParentWidgetTemplate ? ParentWidgetTemplate->GetName() : BP->GetName()), FText::FromName(SlotContentToDelete->GetFName()));
				bTransactionSuccessful = false;
				return TArray<UWidget*>();
			}

			if (UE::UMGEditor::Private::DisplayPasteWarningAndEarlyExit())
			{
				OutErrorMessage = LOCTEXT("PasteWidgets_Canceled", "The paste was canceled.");
				bTransactionSuccessful = false;
				return TArray<UWidget*>();
			}
		}

		ImportWidgets();

		if ( RootPasteWidgets.Num() > 1 )
		{
			OutErrorMessage = LOCTEXT("NamedSlotsOnlyHoldOneWidget", "Can't paste content, a slot can only hold one widget at the root.");
			if (bInteractive)
			{
				FNotificationInfo Info(OutErrorMessage);
				FSlateNotificationManager::Get().AddNotification(Info);
			}

			bTransactionSuccessful = false;
			return TArray<UWidget*>();
		}

		BP->WidgetTree->Modify();

		// If there's a ParentWidgetTemplate, then we're pasting into a named slot of a widget in the tree.
		if (UWidget* NamedSlotHostWidget = ParentWidgetTemplate)
		{
			NamedSlotHostWidget->SetFlags(RF_Transactional);
			NamedSlotHostWidget->Modify();

			INamedSlotInterface* NamedSlotInterface = Cast<INamedSlotInterface>(NamedSlotHostWidget);
			NamedSlotInterface->SetContentForSlot(SlotName, RootPasteWidgets[0]);
		}
		else
		{
			// If there's no ParentWidgetTemplate then we're pasting into the exposed named slots of the widget tree.
			// these are the slots that our parent class is exposing for use externally, but we can also override
			// them as a subclass.

			BP->WidgetTree->Modify();
			BP->WidgetTree->SetContentForSlot(SlotName, RootPasteWidgets[0]);
		}

		// Deleted once the pasted widget holds the slot: a failed paste keeps the old content, and no compile sees the pasted widget outside the tree.
		if (SlotContentToDelete)
		{
			FWidgetBlueprintEditorUtils::DeleteWidgets(BP, { SlotContentToDelete }, FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently);
		}

		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
	}

	return RootPasteWidgets;
}

TArray<FUMGWidgetInfo> UWidgetBlueprintEditorSubsystem::WrapWidgets(UWidgetBlueprint* BP, TArray<UWidget*> Widgets, TSubclassOf<UPanelWidget> WrapperClass)
{
	TArray<FUMGWidgetInfo> Result;
	if (!BP || !WrapperClass.Get() || Widgets.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("WrapWidgets: WidgetBlueprint, WrapperClass, and at least one Widget are required."));
		return Result;
	}

	if (!UE::PropertyEditor::IsClassAllowed(WrapperClass))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("WrapWidgets: WrapperClass '%s' is not permitted in this project."), *WrapperClass->GetName()));
		return Result;
	}

	// The wrapper template returns null for these classes, and the wrappers below are created with CastChecked.
	if (WrapperClass->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("WrapWidgets: WrapperClass '%s' is abstract or deprecated and cannot be instantiated."), *WrapperClass->GetName()));
		return Result;
	}

	for (const UWidget* Widget : Widgets)
	{
		if (!Widget || BP->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("WrapWidgets: Widget '%s' does not belong to WidgetBlueprint '%s'. The passed widget must be in the widget blueprint's tree."), *GetNameSafe(Widget), *BP->GetName()));
			return Result;
		}
	}

	TArray<UWidget*> NewWrappers;

	const FScopedTransaction Transaction(LOCTEXT("WrapWidgets", "Wrap Widgets"));

	TSharedPtr<FWidgetTemplateClass> Template = MakeShareable(new FWidgetTemplateClass(WrapperClass.Get()));

	FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(BP);
	const EWidgetDesignFlags DesignerFlags = BlueprintEditor ? BlueprintEditor->GetCurrentDesignerFlags() : EWidgetDesignFlags::None;

	TSet<UWidget*> WidgetSet(Widgets);
	// When selecting multiple widgets, we only want to create a new wrapping widget around the root-most set of widgets.
	// Remove any that are children of other selected widgets (their parents will be wrapped instead).
	TSet<UWidget*> WidgetsToRemove;
	for (UWidget* Widget : WidgetSet)
	{
		int32 OutIndex;
		for (UPanelWidget* Ancestor = BP->WidgetTree->FindWidgetParent(Widget, OutIndex); Ancestor; Ancestor = BP->WidgetTree->FindWidgetParent(Ancestor, OutIndex))
		{
			if (WidgetSet.Contains(Ancestor))
			{
				WidgetsToRemove.Add(Widget);
				break;
			}
		}
	}
	for (UWidget* Widget : WidgetsToRemove)
	{
		WidgetSet.Remove(Widget);
	}

	// Old Parent -> New Parent Map
	TMap<UPanelWidget*, UPanelWidget*> OldParentToNewParent;

	for (UWidget* Widget : WidgetSet)
	{
		int32 OutIndex;
		UPanelWidget* CurrentParent = BP->WidgetTree->FindWidgetParent(Widget, OutIndex);
		TScriptInterface<INamedSlotInterface> NamedSlotHost = FWidgetBlueprintEditorUtils::FindNamedSlotHostForContent(Widget, BP->WidgetTree);

		// If the widget doesn't currently have a slot or parent, and isn't the root, ignore it.
		if (NamedSlotHost == nullptr && CurrentParent == nullptr && Widget != BP->WidgetTree->RootWidget)
		{
			continue;
		}

		Widget->Modify();
		BP->WidgetTree->SetFlags(RF_Transactional);
		BP->WidgetTree->Modify();

		if (NamedSlotHost)
		{
			// If this is a named slot, we need to properly remove and reassign the slot content
			if (UObject* NamedSlotObject = NamedSlotHost.GetObject())
			{
				NamedSlotObject->SetFlags(RF_Transactional);
				NamedSlotObject->Modify();

				UPanelWidget* NewSlotContents = CastChecked<UPanelWidget>(Template->Create(BP->WidgetTree));
				NewSlotContents->SetDesignerFlags(DesignerFlags);

				BP->OnVariableAdded(NewSlotContents->GetFName());

				FWidgetBlueprintEditorUtils::ReplaceNamedSlotHostContent(Widget, NamedSlotHost, NewSlotContents);

				NewSlotContents->AddChild(Widget);
				NewWrappers.AddUnique(NewSlotContents);
			}
		}
		else if (CurrentParent)
		{
			UPanelWidget*& NewWrapperWidget = OldParentToNewParent.FindOrAdd(CurrentParent);
			if (NewWrapperWidget == nullptr || !NewWrapperWidget->CanAddMoreChildren())
			{
				NewWrapperWidget = CastChecked<UPanelWidget>(Template->Create(BP->WidgetTree));
				NewWrapperWidget->SetDesignerFlags(DesignerFlags);

				BP->OnVariableAdded(NewWrapperWidget->GetFName());

				CurrentParent->SetFlags(RF_Transactional);
				CurrentParent->Modify();
				CurrentParent->ReplaceChildAt(OutIndex, NewWrapperWidget);
				NewWrappers.AddUnique(NewWrapperWidget);
			}

			if (NewWrapperWidget != nullptr && NewWrapperWidget->CanAddMoreChildren())
			{
				NewWrapperWidget->Modify();
				NewWrapperWidget->AddChild(Widget);
			}
		}
		else
		{
			UPanelWidget* NewRootContents = CastChecked<UPanelWidget>(Template->Create(BP->WidgetTree));
			NewRootContents->SetDesignerFlags(DesignerFlags);

			BP->OnVariableAdded(NewRootContents->GetFName());

			BP->WidgetTree->RootWidget = NewRootContents;
			NewRootContents->AddChild(Widget);
			NewWrappers.AddUnique(NewRootContents);
		}
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);

	for (UWidget* Wrapper : NewWrappers)
	{
		Result.Add(UWidgetBlueprintEditorSubsystem::GetWidgetInfo(Wrapper, Wrapper->GetParent()));
	}
	return Result;
}

bool UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(UWidgetBlueprint* WidgetBlueprint, UWidget* WidgetToReplace, FText& OutErrorMessage)
{
	if (!WidgetBlueprint || !WidgetToReplace)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithChild_InvalidParams", "WidgetBlueprint and WidgetToReplace must both be valid.");
		return false;
	}

	UWidgetTree* WidgetTree = WidgetBlueprint->WidgetTree;
	if (!WidgetTree || WidgetTree->FindWidget(WidgetToReplace->GetFName()) != WidgetToReplace)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithChild_NotInTree", "Widget to replace is not in the blueprint's widget tree.");
		return false;
	}

	UPanelWidget* ExistingPanelTemplate = Cast<UPanelWidget>(WidgetToReplace);
	if (!ExistingPanelTemplate)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithChild_NotPanel", "Widget to replace must be a UPanelWidget.");
		return false;
	}

	if (ExistingPanelTemplate->GetChildrenCount() != 1)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithChild_NotExactlyOneChild", "Panel widget must have exactly one child.");
		return false;
	}

	UWidget* FirstChildTemplate = ExistingPanelTemplate->GetChildAt(0);
	if (!FirstChildTemplate)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithChild_NullChild", "Panel widget's first child is null.");
		return false;
	}

	FScopedTransaction Transaction(LOCTEXT("ReplaceWidgets", "Replace Widgets"));

	ExistingPanelTemplate->SetFlags(RF_Transactional);
	ExistingPanelTemplate->Modify();

	FirstChildTemplate->SetFlags(RF_Transactional);
	FirstChildTemplate->Modify();

	if (TScriptInterface<INamedSlotInterface> NamedSlotHost = FWidgetBlueprintEditorUtils::FindNamedSlotHostForContent(ExistingPanelTemplate, WidgetBlueprint->WidgetTree))
	{
		FWidgetBlueprintEditorUtils::ReplaceNamedSlotHostContent(ExistingPanelTemplate, NamedSlotHost, FirstChildTemplate);
	}
	else if (UPanelWidget* PanelParentTemplate = ExistingPanelTemplate->GetParent())
	{
		PanelParentTemplate->Modify();

		FirstChildTemplate->RemoveFromParent();
		PanelParentTemplate->ReplaceChild(ExistingPanelTemplate, FirstChildTemplate);
	}
	else if (ExistingPanelTemplate == WidgetBlueprint->WidgetTree->RootWidget)
	{
		FirstChildTemplate->RemoveFromParent();

		WidgetBlueprint->WidgetTree->Modify();
		WidgetBlueprint->WidgetTree->RootWidget = FirstChildTemplate;
	}
	else
	{
		Transaction.Cancel();
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithChild_NoParent", "Widget to replace has no parent and is not the root widget.");
		return false;
	}

	FWidgetBlueprintEditorUtils::DeleteWidgets(WidgetBlueprint, {WidgetToReplace}, FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return true;
}

bool UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(UWidgetBlueprint* WidgetBlueprint, UWidget* WidgetToReplace, FName NamedSlot, FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType DeleteWarningType, FText& OutErrorMessage)
{
	if (!WidgetBlueprint || !WidgetToReplace)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithNamedSlot_InvalidParams", "WidgetBlueprint and WidgetToReplace must both be valid.");
		return false;
	}

	if (NamedSlot.IsNone())
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithNamedSlot_NoneSlot", "NamedSlot must not be None.");
		return false;
	}

	UWidgetTree* WidgetTree = WidgetBlueprint->WidgetTree;
	if (!WidgetTree || WidgetTree->FindWidget(WidgetToReplace->GetFName()) != WidgetToReplace)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithNamedSlot_NotInTree", "Widget to replace is not in the blueprint's widget tree.");
		return false;
	}

	INamedSlotInterface* ExistingNamedSlotContainerTemplate = Cast<INamedSlotInterface>(WidgetToReplace);
	if (!ExistingNamedSlotContainerTemplate)
	{
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithNamedSlot_NotNamedSlotHost", "Widget to replace does not implement INamedSlotInterface.");
		return false;
	}

	UWidget* NamedSlotContentTemplate = ExistingNamedSlotContainerTemplate->GetContentForSlot(NamedSlot);
	if (!NamedSlotContentTemplate)
	{
		OutErrorMessage = FText::Format(
			LOCTEXT("ReplaceWidgetWithNamedSlot_EmptySlot", "Named slot '{0}' has no content."),
			FText::FromName(NamedSlot));
		return false;
	}

	FScopedTransaction Transaction(LOCTEXT("ReplaceWidgets", "Replace Widgets"));

	WidgetToReplace->SetFlags(RF_Transactional);
	WidgetToReplace->Modify();

	NamedSlotContentTemplate->SetFlags(RF_Transactional);
	NamedSlotContentTemplate->Modify();

	if (TScriptInterface<INamedSlotInterface> NamedSlotHost = FWidgetBlueprintEditorUtils::FindNamedSlotHostForContent(WidgetToReplace, WidgetBlueprint->WidgetTree))
	{
		FWidgetBlueprintEditorUtils::ReplaceNamedSlotHostContent(WidgetToReplace, NamedSlotHost, NamedSlotContentTemplate);
	}
	else if (UPanelWidget* PanelParentTemplate = WidgetToReplace->GetParent())
	{
		PanelParentTemplate->Modify();

		if (TScriptInterface<INamedSlotInterface> ContentNamedSlotHost = FWidgetBlueprintEditorUtils::FindNamedSlotHostForContent(NamedSlotContentTemplate, WidgetBlueprint->WidgetTree))
		{
			FWidgetBlueprintEditorUtils::RemoveNamedSlotHostContent(NamedSlotContentTemplate, ContentNamedSlotHost);
		}

		PanelParentTemplate->ReplaceChild(WidgetToReplace, NamedSlotContentTemplate);
	}
	else if (WidgetToReplace == WidgetBlueprint->WidgetTree->RootWidget)
	{
		if (UPanelWidget* Parent = NamedSlotContentTemplate->GetParent())
		{
			Parent->Modify();
			NamedSlotContentTemplate->RemoveFromParent();
		}

		WidgetBlueprint->WidgetTree->Modify();
		WidgetBlueprint->WidgetTree->RootWidget = NamedSlotContentTemplate;
	}
	else
	{
		Transaction.Cancel();
		OutErrorMessage = LOCTEXT("ReplaceWidgetWithNamedSlot_NoParent", "Widget to replace has no parent and is not the root widget.");
		return false;
	}

	FWidgetBlueprintEditorUtils::DeleteWidgets(WidgetBlueprint, {WidgetToReplace}, DeleteWarningType);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return true;
}

const UWidgetBlueprint* UWidgetBlueprintEditorSubsystem::FindWidgetTreeOwningBlueprint(const UWidgetBlueprint* WidgetBlueprint)
{
	for (const UWidgetBlueprint* Current = WidgetBlueprint; Current;
		Current = Cast<UWidgetBlueprint>(UBlueprint::GetBlueprintFromClass(Current->ParentClass)))
	{
		if (Current->WidgetTree && Current->WidgetTree->RootWidget)
		{
			return Current;
		}
	}
	return WidgetBlueprint;
}

void UWidgetBlueprintEditorSubsystem::WalkWidgetTree(
	const UWidgetBlueprint* WidgetBlueprint,
	const UWidget* StartWidget,
	int32 MaxDepth,
	TFunctionRef<void(const UWidget* Widget, int32 Depth, FName SlotName)> Visitor)
{
	if (!WidgetBlueprint || !WidgetBlueprint->WidgetTree) return;

	const UWidgetBlueprint* TreeOwner = FindWidgetTreeOwningBlueprint(WidgetBlueprint);
	const UWidget* Root = StartWidget ? StartWidget : TreeOwner->WidgetTree->RootWidget.Get();
	if (!Root) return;

	const TMap<FName, UWidget*> InheritedSlotContent = Private::CollectInheritedNamedSlotContent(WidgetBlueprint, TreeOwner);
	TSet<const UWidget*> Visited;
	Private::WalkImpl(Root, 0, NAME_None, MaxDepth, Visitor, InheritedSlotContent, Visited);
}

int32 UWidgetBlueprintEditorSubsystem::ComputeWidgetTreeDepth(
	const UWidgetBlueprint* WidgetBlueprint,
	const UWidget* StartWidget)
{
	if (!WidgetBlueprint || !WidgetBlueprint->WidgetTree) return -1;

	int32 MaxVisitedDepth = 0;
	WalkWidgetTree(WidgetBlueprint, StartWidget, INDEX_NONE, [&MaxVisitedDepth](const UWidget* Widget, int32 Depth, FName SlotName)
	{
		MaxVisitedDepth = FMath::Max(MaxVisitedDepth, Depth);
	});
	return MaxVisitedDepth;
}

bool UWidgetBlueprintEditorSubsystem::CanSetContentInNamedSlot(UWidgetBlueprint* WidgetBlueprint, INamedSlotInterface* NamedSlotHost, FName SlotName, UWidget* Content, FText& OutErrorMessage)
{
	if (!WidgetBlueprint)
	{
		OutErrorMessage = LOCTEXT("NamedslotWidgetBlueprintInvalid", "WidgetBlueprint is invalid.");
		return false;
	}

	if (!NamedSlotHost)
	{
		OutErrorMessage = LOCTEXT("NamedSlotHostInvalid", "Named Slot host is invalid.");
		return false;
	}

	if (NamedSlotHost->GetContentForSlot(SlotName) != nullptr)
	{
		OutErrorMessage = LOCTEXT("NamedSlotAlreadyFull", "Named Slot already has a child.");
		return false;
	}

	if (UWidget* NamedSlotHostWidget = Cast<UWidget>(NamedSlotHost))
	{
		if (!UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(WidgetBlueprint, Content, NamedSlotHostWidget))
		{
			OutErrorMessage = LOCTEXT("CantMakeWidgetChildOfChildren", "Can't make widget a child of its children.");
			return false;
		}
	}

	if (!WidgetBlueprint->IsWidgetFreeFromCircularReferences(Cast<UUserWidget>(Content)))
	{
		OutErrorMessage = LOCTEXT("CantMakeWidgetBlueprintChildOfItself", "Can't add a widget blueprint as a child of itself.");
		return false;
	}

	return true;
}

void UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(UWidgetBlueprint* WidgetBlueprint, INamedSlotInterface* NamedSlotHost, FName SlotName, UWidget* Content)
{
	if (!WidgetBlueprint || !Content || !NamedSlotHost)
	{
		return;
	}

	FScopedTransaction Transaction(LOCTEXT("AddWidgetFromTemplate", "Add Widget"));

	WidgetBlueprint->WidgetTree->SetFlags(RF_Transactional);
	WidgetBlueprint->WidgetTree->Modify();

	WidgetBlueprint->OnVariableAdded(Content->GetFName());
	SetNamedSlotContent(WidgetBlueprint, NamedSlotHost, SlotName, Content);
}

void UWidgetBlueprintEditorSubsystem::MoveContentToNamedSlot(UWidgetBlueprint* WidgetBlueprint, INamedSlotInterface* NamedSlotHost, FName SlotName, UWidget* Content)
{
	if (!WidgetBlueprint || !Content || !NamedSlotHost)
	{
		return;
	}

	WidgetBlueprint->WidgetTree->SetFlags(RF_Transactional);
	WidgetBlueprint->WidgetTree->Modify();

	// We don't know if this widget is being removed from a named slot and RemoveFromParent is not enough to take care of this
	if (UWidget* SourceNamedSlotHostWidget = FWidgetBlueprintEditorUtils::FindNamedSlotHostWidgetForContent(Content, WidgetBlueprint->WidgetTree))
	{
		if (TScriptInterface<INamedSlotInterface> SourceNamedSlotHost = TScriptInterface<INamedSlotInterface>(SourceNamedSlotHostWidget))
		{
			SourceNamedSlotHostWidget->SetFlags(RF_Transactional);
			SourceNamedSlotHostWidget->Modify();
			FWidgetBlueprintEditorUtils::RemoveNamedSlotHostContent(Content, SourceNamedSlotHost);
		}
	}
	else
	{
		FName SourceSlotName = WidgetBlueprint->WidgetTree->FindSlotForContent(Content);
		if (SourceSlotName != NAME_None)
		{
			WidgetBlueprint->WidgetTree->SetContentForSlot(SourceSlotName, nullptr);
		}
	}

	Content->RemoveFromParent();

	SetNamedSlotContent(WidgetBlueprint, NamedSlotHost, SlotName, Content);
}

void UWidgetBlueprintEditorSubsystem::SetNamedSlotContent(UWidgetBlueprint* WidgetBlueprint, INamedSlotInterface* NamedSlotHost, FName SlotName, UWidget* Content)
{
	if (!WidgetBlueprint || !Content || !NamedSlotHost)
	{
		return;
	}

	if (UObject* NamedSlotHostObject = Cast<UObject>(NamedSlotHost))
	{
		NamedSlotHostObject->SetFlags(RF_Transactional);
		NamedSlotHostObject->Modify();
	}

	NamedSlotHost->SetContentForSlot(SlotName, Content);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
}

// ============================================================================
// Internal helpers
// ============================================================================

namespace UE::UMGEditor::Private
{

/**
 * Rejects folder paths the agent must not create assets in. Duplicates UToolsetLibrary::ValidateAssetPath
 * because that lives in the ToolsetRegistry plugin, which this module does not depend on; the
 * allowed roots are rebuilt from IPluginManager. CreateWidgetBlueprint below is the only caller and
 * UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint does no path checking, so this is the only
 * guard between a script-supplied path and asset creation.
 *
 * On rejection this raises a script error and returns false. RaiseScriptError broadcasts rather than
 * unwinding, so the caller must return immediately.
 */
bool ValidateAssetPath(const FString& FolderPath)
{
	FString NormalizedPath;
	if (!AssetScriptingUtils::TryConvertToInternalPath(FolderPath, NormalizedPath))
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("FolderPath \"%s\" contains an unresolvable \"..\"."), *FolderPath));
		return false;
	}

	// Test sandboxes mount under the automation-transient dir, outside the content roots.
	FString ResolvedDir;
	if (FPackageName::TryConvertLongPackageNameToFilename(NormalizedPath, ResolvedDir) &&
		FPaths::ConvertRelativePathToFull(ResolvedDir).StartsWith(
			FPaths::ConvertRelativePathToFull(FPaths::AutomationTransientDir())))
	{
		return true;
	}

	// Valid roots: /Game plus the mount of every enabled project or engine content plugin. Other mounts
	// are deliberately rejected. UEditorAssetLibrary::GetProjectRootAssetDirectory is not used because
	// it lives in a plugin this module does not depend on.
	TArray<FString> ValidRoots;
	ValidRoots.Add(TEXT("/Game/"));
	for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetEnabledPlugins())
	{
		if (!Plugin->CanContainContent())
		{
			continue;
		}
		const EPluginLoadedFrom LoadedFrom = Plugin->GetLoadedFrom();
		if (LoadedFrom != EPluginLoadedFrom::Project && LoadedFrom != EPluginLoadedFrom::Engine)
		{
			continue;
		}
		const FString Mount = Plugin->GetMountedAssetPath();
		if (!Mount.IsEmpty())
		{
			ValidRoots.Add(Mount);
		}
	}

	bool bUnderValidRoot = false;
	for (FString Root : ValidRoots)
	{
		if (Root.EndsWith(TEXT("/")))
		{
			Root.LeftChopInline(1);
		}
		if (NormalizedPath.Equals(Root, ESearchCase::IgnoreCase) ||
			NormalizedPath.StartsWith(Root + TEXT("/"), ESearchCase::IgnoreCase))
		{
			bUnderValidRoot = true;
			break;
		}
	}

	if (!bUnderValidRoot)
	{
		// A project can have over a hundred valid roots; listing them all floods the log, so cap the list.
		constexpr int32 MaxRootsToList = 15;
		FString RootsSummary;
		if (ValidRoots.Num() <= MaxRootsToList)
		{
			RootsSummary = FString::Join(ValidRoots, TEXT(", "));
		}
		else
		{
			TArray<FString> ShownRoots;
			ShownRoots.Append(ValidRoots.GetData(), MaxRootsToList);
			RootsSummary = FString::Printf(
				TEXT("%s, and %d more; look up the writable paths for the full list"),
				*FString::Join(ShownRoots, TEXT(", ")), ValidRoots.Num() - MaxRootsToList);
		}
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("FolderPath \"%s\" is outside this project's valid asset roots (%s)."),
			*NormalizedPath, *RootsSummary));
		return false;
	}

	// UEFN projects narrow writability to the plugins the open project owns; a no-op for a plain .uproject.
	if (!IAssetTools::Get().AllPassWritableFolderFilter({ NormalizedPath }))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("FolderPath \"%s\" is not writable in this project."), *NormalizedPath));
		return false;
	}

	return true;
}

/**
 * Returns an FSoftClassPath that round-trips through TSubclassOf.
 * Native classes: /Script/UMG.TextBlock (works as-is).
 * Blueprint classes: FSoftClassPath(GeneratedClass) produces a _C subobject path
 * that ToolsetRegistry's FSoftObjectPath::TryLoad can't resolve. Use the Blueprint
 * asset path instead - ToolsetRegistry loads the Blueprint and extracts the class.
 */
FSoftClassPath GetResolvableClassPath(UClass* Class)
{
	if (Class && Class->ClassGeneratedBy)
	{
		return FSoftClassPath(Class->ClassGeneratedBy->GetPathName());
	}
	return FSoftClassPath(Class);
}

/**
 * Returns true if WidgetName matches any UPROPERTY on the blueprint's parent class.
 * GUID registration is skipped for these names - the compiler maps them to the
 * existing C++ property (BindWidget, BindWidgetOptional, or any other UPROPERTY).
 */
bool IsParentClassPropertyName(UWidgetBlueprint* BP, FName WidgetName)
{
	if (!BP || WidgetName.IsNone())
	{
		return false;
	}

	UClass* ParentClass = BP->ParentClass;
	if (!ParentClass)
	{
		return false;
	}

	return FindFProperty<FProperty>(ParentClass, WidgetName) != nullptr;
}

/** Inherited when it comes from a parent Widget Blueprint's tree, or is named after a parent class property. */
bool IsInheritedWidget(UWidgetBlueprint* BP, const UWidget* Widget)
{
	return !Widget->IsIn(BP->WidgetTree) || IsParentClassPropertyName(BP, Widget->GetFName());
}

/**
 * Depth-first walk of the widget tree. NamedSlotHostWidget is set when recursing into named slot content.
 * InheritedSlotContent is collected as the content of the UNamedSlot with the same name.
 */
void CollectWidgets(UWidget* Widget, UPanelWidget* Parent, UWidget* NamedSlotHostWidget, UWidgetBlueprint* BP,
	const TMap<FName, UWidget*>& InheritedSlotContent, TArray<FUMGWidgetInfo>& OutWidgets)
{
	if (!Widget)
	{
		return;
	}

	FUMGWidgetInfo Info;
	Info.Widget = Widget;
	Info.Parent = Parent;
	Info.Slot = Widget->Slot;

	Info.NamedSlotHost = NamedSlotHostWidget;
	Info.WidgetClassPath = GetResolvableClassPath(Widget->GetClass());
	Info.WidgetName = Widget->GetFName();
	Info.bInherited = IsInheritedWidget(BP, Widget);
	Info.bIsVariable = Widget->bIsVariable;
	Info.VariableCategory = Widget->GetCategoryName();
	OutWidgets.Add(MoveTemp(Info));

	if (Widget->IsA<UNamedSlot>())
	{
		if (UWidget* const* Content = InheritedSlotContent.Find(Widget->GetFName()))
		{
			CollectWidgets(*Content, nullptr, Widget, BP, InheritedSlotContent, OutWidgets);
		}
	}

	if (UPanelWidget* Panel = Cast<UPanelWidget>(Widget))
	{
		for (int32 i = 0; i < Panel->GetChildrenCount(); i++)
		{
			CollectWidgets(Panel->GetChildAt(i), Panel, nullptr, BP, InheritedSlotContent, OutWidgets);
		}
	}

	if (INamedSlotInterface* SlotHost = Cast<INamedSlotInterface>(Widget))
	{
		TArray<FName> SlotNames;
		SlotHost->GetSlotNames(SlotNames);
		for (const FName& SlotName : SlotNames)
		{
			if (UWidget* Content = SlotHost->GetContentForSlot(SlotName))
			{
				CollectWidgets(Content, nullptr, Widget, BP, InheritedSlotContent, OutWidgets);
			}
		}
	}
}

/** CreateWidgetFromAsset only accepts native classes and uncooked Widget Blueprint classes. Anything else is
 * constructed directly, as the designer does: plain Blueprint classes (e.g. UEFN_TextBlock) and cooked classes,
 * which have no blueprint behind them (e.g. UEFN_Button_Regular). */
UWidget* ConstructWidgetInstance(UWidgetBlueprint* WidgetBlueprint, TSubclassOf<UWidget> WidgetClass, FText& OutErrorMessage)
{
	const bool bIsUncookedWidgetBlueprintClass = Cast<UWidgetBlueprintGeneratedClass>(WidgetClass.Get()) && WidgetClass->ClassGeneratedBy;
	if (WidgetClass->HasAnyClassFlags(CLASS_Native) || bIsUncookedWidgetBlueprintClass)
	{
		FAssetData Asset = FAssetData(WidgetClass.Get());
		return UWidgetBlueprintEditorSubsystem::CreateWidgetFromAsset(WidgetBlueprint, Asset, WidgetBlueprint->WidgetTree, OutErrorMessage);
	}

	if (WidgetClass->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated))
	{
		return nullptr;
	}

	UWidget* NewWidget = WidgetBlueprint->WidgetTree->ConstructWidget<UWidget>(WidgetClass);
	NewWidget->CreatedFromPalette();

	if (UUserWidget* NewUserWidget = Cast<UUserWidget>(NewWidget))
	{
		if (!WidgetBlueprint->IsWidgetFreeFromCircularReferences(NewUserWidget))
		{
			UWidgetBlueprintEditorSubsystem::RemoveTransientWidgetFromTree(WidgetBlueprint, NewWidget);
			OutErrorMessage = NSLOCTEXT("UMGToolSet", "ConstructWidgetInstance_CircularDependency",
				"Circular dependency detected. Can't construct a widget in the widget blueprint");
			return nullptr;
		}
	}

	return NewWidget;
}

/**
 * Sources the category and description from the palette template, which reads asset tags for an unloaded class.
 * ClassOrNativeParent is the loaded class, or the native parent class of an unloaded one.
 */
FUMGWidgetClassEntry MakeWidgetClassEntry(const FWidgetTemplateClass& Template, const FSoftClassPath& ClassPath, const UClass& ClassOrNativeParent)
{
	FUMGWidgetClassEntry Entry;
	Entry.WidgetClass = Template.GetWidgetClass().Get();
	Entry.WidgetClassPath = ClassPath;
	Entry.bIsPanel = ClassOrNativeParent.IsChildOf(UPanelWidget::StaticClass());
	Entry.Category = Template.GetCategory();
	Entry.Description = Template.GetToolTipText();
	return Entry;
}

/**
 * Returns Key's value from every class (Class up to UWidget) that sets it directly, base class first.
 * Class metadata is not inherited, so each declaring class contributes one entry.
 */
TArray<FString> CollectNavigationMeta(UClass* Class, const TCHAR* Key, bool bShouldStopAtFirstMatch = false)
{
	TArray<FString> Values;
	for (UClass* Cur = Class; Cur && Cur->IsChildOf(UWidget::StaticClass()); Cur = Cur->GetSuperClass())
	{
		if (Cur->HasMetaData(Key))
		{
			// Walking derived->base but prepending, so the final order is base->derived.
			Values.Insert(Cur->GetMetaData(Key), 0);

			if (bShouldStopAtFirstMatch)
			{
				return Values;
			}
		}
	}
	return Values;
}

TArray<FString> SplitAndTrim(const FString& Source, const TCHAR Delim)
{
	TArray<FString> Result;
	if (Source.IsEmpty())
	{
		return Result;
	}
	TArray<FString> Raw;
	Source.ParseIntoArray(Raw, *FString::Chr(Delim), /*InCullEmpty*/ false);
	for (FString& Entry : Raw)
	{
		Entry.TrimStartAndEndInline();
		if (!Entry.IsEmpty())
		{
			Result.Add(MoveTemp(Entry));
		}
	}
	return Result;
}

/**
 * Builds a FUMGNavigationDoc from the Navigation* UCLASS meta keys, accumulating up the class chain
 * (base class first). ChildFocusPolicy comes from the leafmost class that defines it.
 * bDocumented is true when any Navigation* key resolved on the class or an ancestor up to UWidget.
 */
FUMGNavigationDoc MakeNavigationDoc(UClass* Class)
{
	FUMGNavigationDoc Doc;
	Doc.WidgetClass = Class;

	auto ResolveJoined = [&](const TCHAR* Key, FString& Out, bool bShouldStopAtFirstMatch = false)
	{
		const TArray<FString> Values = CollectNavigationMeta(Class, Key, bShouldStopAtFirstMatch);
		if (Values.Num() > 0)
		{
			Doc.bDocumented = true;
			Out = FString::Join(Values, TEXT(" "));
		}
	};

	ResolveJoined(TEXT("NavigationChildFocusPolicy"), Doc.ChildFocusPolicy, true);
	ResolveJoined(TEXT("NavigationNotes"), Doc.Notes);

	// NavigationRelatedProperties holds only property names (comma-separated); each effect comes from the
	// property's own doc comment (ToolTip metadata), which keeps the meta value under UHT's 1024-char limit.
	// Name lists are unioned across the class chain so a leaf (e.g. UTileView) also reports its bases'
	// properties. Duplicates are dropped, keeping the base-class occurrence.
	const TArray<FString> RelatedLists = CollectNavigationMeta(Class, TEXT("NavigationRelatedProperties"));
	if (RelatedLists.Num() > 0)
	{
		Doc.bDocumented = true;
		TSet<FName> SeenNames;
		for (const FString& ListStr : RelatedLists)
		{
			for (const FString& Name : SplitAndTrim(ListStr, TEXT(',')))
			{
				bool bAlreadySeen = false;
				SeenNames.Add(FName(*Name), &bAlreadySeen);
				if (bAlreadySeen)
				{
					continue;
				}
				FUMGNavigationRelatedProperty Prop;
				Prop.Name = Name;
				if (const FProperty* Property = FindFProperty<FProperty>(Class, *Name))
				{
					Prop.Effect = Property->GetMetaData(TEXT("ToolTip"));
				}
				Doc.RelatedProperties.Add(MoveTemp(Prop));
			}
		}
	}

	return Doc;
}

/**
 * Walks the blueprint-visible members declared on OldClass above UWidget/UUserWidget and
 * collects those that have no compatible counterpart on NewClass, with a per-member reason.
 */
static void CollectUnmatchedMembers(UClass* OldClass, UClass* NewClass, TArray<FWidgetUnmatchedMember>& OutUnmatchedProperties, TArray<FWidgetUnmatchedMember>& OutUnmatchedFunctions)
{
	if (!OldClass || !NewClass)
	{
		return;
	}

	for (TFieldIterator<FProperty> PropertyIt(OldClass); PropertyIt && PropertyIt.GetStruct() != UUserWidget::StaticClass() && PropertyIt.GetStruct() != UWidget::StaticClass(); ++PropertyIt)
	{
		FProperty* Property = *PropertyIt;
		if (!Property || !Property->HasAnyPropertyFlags(CPF_BlueprintVisible | CPF_BlueprintAssignable))
		{
			continue;
		}
		FText Reason;
		if (!UWidgetBlueprintEditorSubsystem::DoesPropertyExistInClass(NewClass, Property, Reason))
		{
			OutUnmatchedProperties.Add(FWidgetUnmatchedMember{ Property->GetFName(), MoveTemp(Reason) });
		}
	}

	for (TFieldIterator<UFunction> FuncIt(OldClass); FuncIt && FuncIt.GetStruct() != UUserWidget::StaticClass() && FuncIt.GetStruct() != UWidget::StaticClass(); ++FuncIt)
	{
		UFunction* Function = *FuncIt;
		if (!Function || !Function->HasAnyFunctionFlags(FUNC_BlueprintCallable | FUNC_BlueprintEvent))
		{
			continue;
		}
		FText Reason;
		if (!UWidgetBlueprintEditorSubsystem::DoesFunctionExistInClass(NewClass, Function, Reason))
		{
			OutUnmatchedFunctions.Add(FWidgetUnmatchedMember{ Function->GetFName(), MoveTemp(Reason) });
		}
	}
}

/**
 * Walks the blueprint and records every member of OldClass referenced through the named widget
 * variable: graph nodes (both pin-flow and name-keyed), legacy delegate bindings, animation
 * property tracks, and extension-defined references via UWidgetBlueprintExtension.
 */
static void CollectReferencedMembers(UWidgetBlueprint* BP, UClass* OldClass, FName VariableName, TSet<FName>& OutReferencedProperties, TSet<FName>& OutReferencedFunctions)
{
	if (!BP || !OldClass || VariableName.IsNone())
	{
		return;
	}

	TArray<UEdGraph*> AllGraphs;
	BP->GetAllGraphs(AllGraphs);

	// Get any graph not included in GetAllGraphs
	TSet<UEdGraph*> SeenGraphs(AllGraphs);
	ForEachObjectWithOuter(BP, [&AllGraphs, &SeenGraphs](UObject* Inner)
		{
			if (UEdGraph* Graph = Cast<UEdGraph>(Inner))
			{
				bool bAlreadyIn = false;
				SeenGraphs.Add(Graph, &bAlreadyIn);
				if (!bAlreadyIn)
				{
					AllGraphs.Add(Graph);
					Graph->GetAllChildrenGraphs(AllGraphs);
				}
			}
		}, EGetObjectsFlags::IncludeNestedObjects);

	// Phase 1: BFS forward from the variable's Get nodes, following the widget value through
	// reroutes / casts / array gets / selects.
	TArray<UEdGraphPin*> Worklist;
	for (UEdGraph* Graph : AllGraphs)
	{
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			if (UK2Node_VariableGet* VarGet = Cast<UK2Node_VariableGet>(Node))
			{
				if (VarGet->VariableReference.IsSelfContext() && VarGet->GetVarName() == VariableName)
				{
					if (UEdGraphPin* ValuePin = VarGet->GetValuePin())
					{
						Worklist.Append(ValuePin->LinkedTo);
					}
				}
			}
		}
	}

	TSet<UEdGraphNode*> VisitedNodes;
	for (int32 WorkIdx = 0; WorkIdx < Worklist.Num(); ++WorkIdx)
	{
		UEdGraphNode* Node = Worklist[WorkIdx]->GetOwningNode();
		bool bAlreadyVisited = false;
		VisitedNodes.Add(Node, &bAlreadyVisited);
		if (bAlreadyVisited)
		{
			continue;
		}

		if (UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Node))
		{
			if (UEdGraphPin* Out = Knot->GetOutputPin())
			{
				Worklist.Append(Out->LinkedTo);
			}
		}
		else if (UK2Node_DynamicCast* CastNode = Cast<UK2Node_DynamicCast>(Node))
		{
			if (UEdGraphPin* CastResult = CastNode->GetCastResultPin())
			{
				Worklist.Append(CastResult->LinkedTo);
			}
		}
		else if (UK2Node_GetArrayItem* GetItem = Cast<UK2Node_GetArrayItem>(Node))
		{
			if (UEdGraphPin* Result = GetItem->GetResultPin())
			{
				Worklist.Append(Result->LinkedTo);
			}
		}
		else if (UK2Node_Select* SelectNode = Cast<UK2Node_Select>(Node))
		{
			if (UEdGraphPin* Ret = SelectNode->GetReturnValuePin())
			{
				Worklist.Append(Ret->LinkedTo);
			}
		}
		else if (Cast<UK2Node_StructMemberGet>(Node) != nullptr)
		{
			for (UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin->Direction == EGPD_Output && Pin->PinType.PinSubCategoryObject.Get() == OldClass)
				{
					Worklist.Append(Pin->LinkedTo);
				}
			}
		}
		else if (UK2Node_CallFunction* CallNode = Cast<UK2Node_CallFunction>(Node))
		{
			if (CallNode->FunctionReference.GetMemberParentClass() == OldClass)
			{
				OutReferencedFunctions.Add(CallNode->FunctionReference.GetMemberName());
			}
		}
		else if (UK2Node_BaseMCDelegate* DelegateNode = Cast<UK2Node_BaseMCDelegate>(Node))
		{
			if (DelegateNode->DelegateReference.GetMemberParentClass() == OldClass)
			{
				OutReferencedFunctions.Add(DelegateNode->DelegateReference.GetMemberName());
			}
		}
		else if (UK2Node_Variable* VarNode = Cast<UK2Node_Variable>(Node))
		{
			if (!VarNode->VariableReference.IsSelfContext() &&
				!VarNode->VariableReference.IsLocalScope() &&
				VarNode->VariableReference.GetMemberParentClass() == OldClass)
			{
				OutReferencedProperties.Add(VarNode->VariableReference.GetMemberName());
			}
		}
	}

	// Phase 2: name-keyed references that don't flow through pins.
	for (UEdGraph* Graph : AllGraphs)
	{
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			if (UK2Node_ComponentBoundEvent* EventNode = Cast<UK2Node_ComponentBoundEvent>(Node))
			{
				if (EventNode->ComponentPropertyName == VariableName && EventNode->DelegateOwnerClass == OldClass)
				{
					OutReferencedFunctions.Add(EventNode->DelegatePropertyName);
				}
			}
			else if (UK2Node_CallFunctionOnMember* MemberCallNode = Cast<UK2Node_CallFunctionOnMember>(Node))
			{
				if (MemberCallNode->MemberVariableToCallOn.GetMemberName() == VariableName &&
					MemberCallNode->FunctionReference.GetMemberParentClass() == OldClass)
				{
					OutReferencedFunctions.Add(MemberCallNode->FunctionReference.GetMemberName());
				}
			}
		}
	}

	// Phase 3: legacy property-delegate bindings.
	const FString VariableNameString = VariableName.ToString();
	for (const FDelegateEditorBinding& Binding : BP->Bindings)
	{
		if (Binding.ObjectName == VariableNameString && !Binding.PropertyName.IsNone())
		{
			OutReferencedProperties.Add(Binding.PropertyName);
		}
	}

	// Phase 4: animation bindings. Each binding is keyed by widget name; each tracked property
	// inside the bound possessable identifies a property on the widget.
	for (UWidgetAnimation* Animation : BP->Animations)
	{
		if (!Animation || !Animation->MovieScene)
		{
			continue;
		}
		for (const FWidgetAnimationBinding& AnimBinding : Animation->AnimationBindings)
		{
			if (AnimBinding.WidgetName != VariableName)
			{
				continue;
			}
			const FMovieSceneBinding* SceneBinding = Animation->MovieScene->FindBinding(AnimBinding.AnimationGuid);
			if (!SceneBinding)
			{
				continue;
			}
			for (UMovieSceneTrack* Track : SceneBinding->GetTracks())
			{
				if (UMovieScenePropertyTrack* PropertyTrack = Cast<UMovieScenePropertyTrack>(Track))
				{
					const FName AnimatedProperty = PropertyTrack->GetPropertyName();
					if (!AnimatedProperty.IsNone())
					{
						OutReferencedProperties.Add(AnimatedProperty);
					}
				}
			}
		}
	}

	// Phase 5: extension-defined references. Each UWidgetBlueprintExtension reports its own
	// widget-member references via GatherWidgetMemberReferences
	for (const TObjectPtr<UBlueprintExtension>& Extension : BP->GetExtensions())
	{
		if (const UWidgetBlueprintExtension* WidgetExt = Cast<UWidgetBlueprintExtension>(Extension))
		{
			WidgetExt->GatherWidgetMemberReferences(VariableName, OldClass, OutReferencedProperties, OutReferencedFunctions);
		}
	}
}
} // namespace UE::UMGEditor::Private

UWidgetBlueprintEditorSubsystem* UWidgetBlueprintEditorSubsystem::Get()
{
	return GEditor ? GEditor->GetEditorSubsystem<UWidgetBlueprintEditorSubsystem>() : nullptr;
}

UObject* UWidgetBlueprintEditorSubsystem::ResolveToolDispatchTarget() const
{
	return Get();
}

TArray<FName> UWidgetBlueprintEditorSubsystem::GetToolsToHide_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const
{
	if (!Provider->IsRestricted())
	{
		return {};
	}

	// The first three are Blueprint-graph authoring affordances - variable exposure and categories, and delegate
	// event nodes - that a restricted host shouldn't offer. BindToEventProperty has a deprecated overload, so
	// its name cannot be checked at compile time. The analysis tools read assets without folder
	// permission checks (GetViewModelConnectionMap searches every Widget Blueprint), so they stay hidden.
	// CreateNativeBaseClass writes and compiles C++.
	return {
		GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, ToggleWidgetAsVariable),
		GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, SetWidgetVariableCategory),
		FName(TEXT("BindToEventProperty")),
		GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, DescribeWidget),
		GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, GetWidgetTreeDepth),
		GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, TraceWidgetPropertyOverrides),
		GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, GetWidgetConnectionMap),
		GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, GetViewModelConnectionMap),
		GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintEditorSubsystem, CreateNativeBaseClass)
	};
}

FUMGWidgetInfo UWidgetBlueprintEditorSubsystem::GetWidgetInfo(UWidget* Widget, UPanelWidget* Parent)
{
	FUMGWidgetInfo Info;
	if (!Widget)
	{
		return Info;
	}
	Info.Widget = Widget;
	Info.Parent = Parent;
	Info.Slot = Widget->Slot;

	Info.WidgetClassPath = UE::UMGEditor::Private::GetResolvableClassPath(Widget->GetClass());
	Info.WidgetName = Widget->GetFName();
	Info.bIsVariable = Widget->bIsVariable;
	Info.VariableCategory = Widget->GetCategoryName();
	Info.bInherited = false;
	return Info;
}

// ============================================================================
// Preview export
// ============================================================================

bool UWidgetBlueprintEditorSubsystem::ExportWidgetPreviewToPNG(UWidgetBlueprint* WidgetBlueprint, const FString& Filename)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("ExportWidgetPreviewToPNG: WidgetBlueprint is required."));
		return false;
	}

	if (Filename.TrimStartAndEnd().IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("ExportWidgetPreviewToPNG: Filename is required."));
		return false;
	}

	if (!WidgetBlueprint->GeneratedClass)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("ExportWidgetPreviewToPNG: '%s' has no generated class. Compile it first."), *WidgetBlueprint->GetName()));
		return false;
	}

	if (!FSlateApplication::IsInitialized() || !FApp::CanEverRender())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("ExportWidgetPreviewToPNG: Rendering is unavailable in a commandlet or with -nullrhi."));
		return false;
	}

	UUserWidget* PreviewWidget = Private::CreateUserWidgetForImage(WidgetBlueprint);
	ON_SCOPE_EXIT
	{
		FWidgetBlueprintEditorUtils::DestroyUserWidget(PreviewWidget);
	};

	UTextureRenderTarget2D* RenderTarget2D = NewObject<UTextureRenderTarget2D>();
	if (!FWidgetBlueprintEditorUtils::DrawSWidgetInRenderTarget(PreviewWidget, RenderTarget2D).IsSet())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("ExportWidgetPreviewToPNG: Failed to create image source."));
		return false;
	}

	FBufferArchive Buffer;
	if (!FImageUtils::ExportRenderTarget2DAsPNG(RenderTarget2D, Buffer))
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("ExportWidgetPreviewToPNG: Failed to encode the preview as PNG."));
		return false;
	}

	if (!FFileHelper::SaveArrayToFile(Buffer, *Filename))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("ExportWidgetPreviewToPNG: Failed to write '%s'."), *Filename));
		return false;
	}
	return true;
}

// ============================================================================
// Creation
// ============================================================================

UWidgetBlueprint* UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(const FString& FolderPath, const FString& AssetName, TSubclassOf<UUserWidget> ParentClass)
{
	if (FolderPath.IsEmpty() || AssetName.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CreateWidgetBlueprint: FolderPath and AssetName are required."));
		return nullptr;
	}

	if (!ParentClass)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CreateWidgetBlueprint: ParentClass is required."));
		return nullptr;
	}

	if (!UE::PropertyEditor::IsClassAllowed(ParentClass))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateWidgetBlueprint: ParentClass '%s' is not permitted in this project."), *ParentClass->GetName()));
		return nullptr;
	}

	FString NormalizedPath = FolderPath;
	if (!NormalizedPath.StartsWith(TEXT("/")))
	{
		NormalizedPath = TEXT("/") + NormalizedPath;
	}
	NormalizedPath.RemoveFromEnd(TEXT("/"));

	if (!UE::UMGEditor::Private::ValidateAssetPath(NormalizedPath))
	{
		return nullptr;
	}

	const FString PackagePath = NormalizedPath / AssetName;

	// Do not clobber an existing asset.
	if (FindPackage(nullptr, *PackagePath))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateWidgetBlueprint: Failed to create blueprint '%s' at '%s'. The path already exists."),
			*AssetName, *FolderPath));
		return nullptr;
	}

	UPackage* Package = CreatePackage(*PackagePath);
	if (!Package)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateWidgetBlueprint: Failed to create package for blueprint '%s' at '%s'."),
			*AssetName, *FolderPath));
		return nullptr;
	}

	UClass* RootWidgetClass = GetDefault<UUMGEditorProjectSettings>()->DefaultRootWidget;

	UWidgetBlueprint* BP = UWidgetBlueprintEditorSubsystem::CreateWidgetBlueprint(Package, FName(*AssetName), BPTYPE_Normal, ParentClass, RootWidgetClass, NAME_None, /*bRegisterAndCompile=*/true);

	if (!BP)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateWidgetBlueprint: Failed to create blueprint '%s' at '%s'."),
			*AssetName, *FolderPath));
		return nullptr;
	}

	return BP;
}

FNativeClassCreation UWidgetBlueprintEditorSubsystem::CreateNativeBaseClass(UWidgetBlueprint* WidgetBlueprint, const FString& ClassName,
	const FString& ModuleName, ENativeClassHeaderLocation HeaderLocation, bool bOpenInIDE)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CreateNativeBaseClass: WidgetBlueprint is required."));
		return FNativeClassCreation();
	}

	if (AssetScriptingUtils::GetAssetAccess(*WidgetBlueprint, /*bRequireWritable*/ true) != AssetScriptingUtils::EAssetAccess::Allowed)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateNativeBaseClass: %s is hidden or read-only in this editor."), *WidgetBlueprint->GetName()));
		return FNativeClassCreation();
	}

	UClass* ParentClass = WidgetBlueprint->ParentClass;
	if (!ParentClass || !ParentClass->HasAnyClassFlags(CLASS_Native))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateNativeBaseClass: The parent class of %s, %s, is a Blueprint class; a C++ class can only derive from a C++ class."),
			*WidgetBlueprint->GetName(), *GetNameSafe(ParentClass)));
		return FNativeClassCreation();
	}

	const FString NewClassName = ClassName.IsEmpty() ? WidgetBlueprint->GetName() + TEXT("Base") : ClassName;
	TValueOrError<FNativeClassCreation, FString> Creation = GEditor->GetEditorSubsystem<UNativeClassEditorSubsystem>()->AddNativeClass(
		ParentClass, NewClassName, ModuleName, HeaderLocation, bOpenInIDE);
	if (Creation.HasError())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CreateNativeBaseClass: ") + Creation.GetError());
		return FNativeClassCreation();
	}

	TValueOrError<UClass*, FString> NewParentClass = ReparentToNativeClass(WidgetBlueprint, Creation.GetValue().ModuleName, NewClassName);
	if (NewParentClass.HasError())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("CreateNativeBaseClass: %s was created in %s and %s, but %s"),
			*NewClassName, *Creation.GetValue().HeaderFilePath, *Creation.GetValue().SourceFilePath, *NewParentClass.GetError()));
		return FNativeClassCreation();
	}
	return Creation.StealValue();
}

TValueOrError<UClass*, FString> UWidgetBlueprintEditorSubsystem::ReparentToNativeClass(UWidgetBlueprint* WidgetBlueprint, const FString& ModuleName,
	const FString& ClassName)
{
	if (!WidgetBlueprint)
	{
		return MakeError(TEXT("WidgetBlueprint is required."));
	}

	TValueOrError<UClass*, FString> NativeClass = UNativeClassEditorSubsystem::FindAddedNativeClass(ModuleName, ClassName);
	if (NativeClass.HasError() || WidgetBlueprint->ParentClass == NativeClass.GetValue())
	{
		return NativeClass;
	}

	UClass* NewParentClass = NativeClass.GetValue();
	// The dialog does not block the editor, so the blueprint's parent can change before the class compiles.
	if (!NewParentClass->IsChildOf(WidgetBlueprint->ParentClass))
	{
		return MakeError(FString::Printf(TEXT("%s does not derive from %s, the current parent of %s."),
			*NewParentClass->GetName(), *GetNameSafe(WidgetBlueprint->ParentClass), *WidgetBlueprint->GetName()));
	}
	if (!UBlueprintEditorLibrary::CanReparentBlueprint(WidgetBlueprint, NewParentClass))
	{
		return MakeError(FString::Printf(TEXT("%s cannot be reparented to %s."), *WidgetBlueprint->GetName(), *NewParentClass->GetName()));
	}
	// The reparent compile would replace bytecode that the paused script frame still runs.
	if (FSlateApplication::IsInitialized() && FSlateApplication::Get().InKismetDebuggingMode())
	{
		return MakeError(TEXT("Not supported while Blueprint execution is paused at a breakpoint."));
	}

	const FScopedTransaction Transaction(LOCTEXT("ReparentToNativeClass", "Reparent Blueprint"));
	UBlueprintEditorLibrary::ReparentBlueprint(WidgetBlueprint, NewParentClass);
	return NativeClass;
}

bool UWidgetBlueprintEditorSubsystem::BindToEventProperty(UWidgetBlueprint* WidgetBlueprint, FName EventName, FName PropertyName, UClass* PropertyClass, bool bShouldJumpToNode)
{
	FText ErrorMessage;
	const bool bResult = UWidgetBlueprintEditorSubsystem::BindToEventProperty(WidgetBlueprint, EventName, PropertyName, PropertyClass, bShouldJumpToNode, ErrorMessage);

	// Jumping to an already bound node fails without a message.
	if (!bResult && !ErrorMessage.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(ErrorMessage.ToString());
	}

	return bResult;
}

namespace UE::UMGEditor::Private
{
	/**
	 * The signature a legacy binding of Widget.PropertyName must provide, applying the rules the Details panel uses to offer Bind.
	 * Raises a script error and returns nullptr when the property can't be bound.
	 */
	const UFunction* FindPropertyBindingSignature(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, FName PropertyName, const TCHAR* FunctionName)
	{
		if (!WidgetBlueprint || !Widget || PropertyName.IsNone())
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: WidgetBlueprint, Widget and PropertyName are required."), FunctionName));
			return nullptr;
		}

		if (!WidgetBlueprint->WidgetTree || WidgetBlueprint->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("%s: Widget '%s' does not belong to WidgetBlueprint '%s'. The passed widget must be in the widget blueprint's tree."), FunctionName, *Widget->GetName(), *WidgetBlueprint->GetName()));
			return nullptr;
		}

		if (!WidgetBlueprint->ArePropertyBindingsAllowed())
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: Property bindings are not allowed by the project's UMG Editor settings."), FunctionName));
			return nullptr;
		}

		const FProperty* Property = Widget->GetClass()->FindPropertyByName(PropertyName);
		const FDelegateProperty* DelegateProperty = FindFProperty<FDelegateProperty>(Widget->GetClass(), FName(*(PropertyName.ToString() + TEXT("Delegate"))));
		const UFunction* Signature = DelegateProperty ? DelegateProperty->SignatureFunction.Get() : nullptr;
		const FProperty* SignatureReturn = Signature ? Signature->GetReturnProperty() : nullptr;
		if (!Property || !SignatureReturn || !SignatureReturn->SameType(Property))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("%s: '%s' is not a bindable property of %s. Only properties with a matching %sDelegate can be bound."), FunctionName, *PropertyName.ToString(), *Widget->GetClass()->GetName(), *PropertyName.ToString()));
			return nullptr;
		}
		return Signature;
	}

	/** Whether a property binder can convert from SourceProperty to the type the signature returns. */
	bool HasBinderForSource(const UFunction& Signature, FProperty* SourceProperty)
	{
		FProperty* SignatureReturn = Signature.GetReturnProperty();
		if (!SignatureReturn || !SourceProperty)
		{
			return false;
		}
		const TSubclassOf<UPropertyBinding> Binder = UWidget::FindBinderClassForDestination(SignatureReturn);
		return Binder && Binder->GetDefaultObject<UPropertyBinding>()->IsSupportedSource(SourceProperty);
	}

	bool CanBindFunction(const UFunction& Signature, const UFunction& Function)
	{
		// Only the number of out parameters matters for binding to a script function, so the return parameter flag is ignored.
		if (Function.IsSignatureCompatibleWith(&Signature, UFunction::GetDefaultIgnoredSignatureCompatibilityFlags() | CPF_ReturnParm))
		{
			return true;
		}
		return Function.NumParms == 1 && Signature.NumParms == 1 && HasBinderForSource(Signature, Function.GetReturnProperty());
	}

	/** Adds or replaces the binding of Widget.PropertyName to the field at the end of SourceChain, as the Details panel's Bind menu does. */
	void SetPropertyBinding(UWidgetBlueprint& WidgetBlueprint, const UWidget& Widget, FName PropertyName, const TArray<FFieldVariant>& SourceChain)
	{
		FDelegateEditorBinding Binding;
		Binding.ObjectName = Widget.GetName();
		Binding.PropertyName = PropertyName;
		Binding.SourcePath = FEditorPropertyPath(SourceChain);

		if (const UFunction* Function = SourceChain.Last().Get<UFunction>())
		{
			Binding.FunctionName = Function->GetFName();
			UBlueprint::GetGuidFromClassByFieldName<UFunction>(Function->GetOwnerClass(), Function->GetFName(), Binding.MemberGuid);
			Binding.Kind = EBindingKind::Function;
		}
		else if (const FProperty* SourceProperty = SourceChain.Last().Get<FProperty>())
		{
			Binding.SourceProperty = SourceProperty->GetFName();
			UBlueprint::GetGuidFromClassByFieldName<FProperty>(WidgetBlueprint.SkeletonGeneratedClass, SourceProperty->GetFName(), Binding.MemberGuid);
			Binding.Kind = EBindingKind::Property;
		}

		WidgetBlueprint.Bindings.Remove(Binding);
		WidgetBlueprint.Bindings.AddUnique(Binding);
	}
} // namespace UE::UMGEditor::Private

TArray<FUMGPropertyBindingInfo> UWidgetBlueprintEditorSubsystem::GetPropertyBindings(UWidgetBlueprint* WidgetBlueprint)
{
	TArray<FUMGPropertyBindingInfo> Result;
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetPropertyBindings: WidgetBlueprint is required."));
		return Result;
	}

	Result.Reserve(WidgetBlueprint->Bindings.Num());
	for (const FDelegateEditorBinding& Binding : WidgetBlueprint->Bindings)
	{
		FUMGPropertyBindingInfo& Info = Result.AddDefaulted_GetRef();
		Info.WidgetName = FName(*Binding.ObjectName);
		Info.PropertyName = Binding.PropertyName;
		Info.bIsFunction = Binding.Kind == EBindingKind::Function;
		Info.SourceName = Info.bIsFunction ? Binding.FunctionName : Binding.SourceProperty;

		FCompilerResultsLog IgnoredLog;
		IgnoredLog.bSilentMode = true;
		Info.bIsValid = Binding.DoesBindingTargetExist(WidgetBlueprint)
			&& WidgetBlueprint->SkeletonGeneratedClass
			&& Binding.IsBindingValid(WidgetBlueprint->SkeletonGeneratedClass, WidgetBlueprint, IgnoredLog);
	}
	return Result;
}

bool UWidgetBlueprintEditorSubsystem::BindWidgetProperty(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, FName PropertyName, FName SourceName)
{
	const UFunction* Signature = UE::UMGEditor::Private::FindPropertyBindingSignature(WidgetBlueprint, Widget, PropertyName, TEXT("BindWidgetProperty"));
	if (!Signature)
	{
		return false;
	}

	UClass* SkeletonClass = WidgetBlueprint->SkeletonGeneratedClass;
	UFunction* Function = SkeletonClass && !SourceName.IsNone() ? SkeletonClass->FindFunctionByName(SourceName) : nullptr;
	FProperty* SourceProperty = SkeletonClass && !SourceName.IsNone() && !Function ? SkeletonClass->FindPropertyByName(SourceName) : nullptr;
	if (!Function && !SourceProperty)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("BindWidgetProperty: '%s' is not a function or member variable of '%s'. Compile the blueprint after adding it."), *SourceName.ToString(), *WidgetBlueprint->GetName()));
		return false;
	}

	const bool bIsCompatible = Function
		? UE::UMGEditor::Private::CanBindFunction(*Signature, *Function)
		: UE::UMGEditor::Private::HasBinderForSource(*Signature, SourceProperty);
	if (!bIsCompatible)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("BindWidgetProperty: '%s' can't provide '%s'. A function must take no parameters and return a compatible value; a variable must have a compatible type."),
			*SourceName.ToString(), *PropertyName.ToString()));
		return false;
	}

	{
		const FScopedTransaction Transaction(LOCTEXT("BindWidgetPropertyTransaction", "Bind Widget Property"));
		WidgetBlueprint->Modify();
		TArray<FFieldVariant> SourceChain;
		SourceChain.Add(Function ? FFieldVariant(Function) : FFieldVariant(SourceProperty));
		UE::UMGEditor::Private::SetPropertyBinding(*WidgetBlueprint, *Widget, PropertyName, SourceChain);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return true;
}

FName UWidgetBlueprintEditorSubsystem::CreatePropertyBindingFunction(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, FName PropertyName)
{
	const UFunction* Signature = UE::UMGEditor::Private::FindPropertyBindingSignature(WidgetBlueprint, Widget, PropertyName, TEXT("CreatePropertyBindingFunction"));
	if (!Signature)
	{
		return NAME_None;
	}

	FName FunctionName;
	{
		const FScopedTransaction Transaction(LOCTEXT("CreatePropertyBindingFunctionTransaction", "Create Binding"));
		WidgetBlueprint->Modify();

		// The name the Details panel's Create Binding gives the function.
		const FString WidgetNamePart = Widget->IsGeneratedName() ? FString() : TEXT("_") + Widget->GetName() + TEXT("_");
		const FString BaseName = TEXT("Get") + WidgetNamePart + PropertyName.ToString();
		UEdGraph* FunctionGraph = FBlueprintEditorUtils::CreateNewGraph(WidgetBlueprint, FBlueprintEditorUtils::FindUniqueKismetName(WidgetBlueprint, BaseName), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
		FBlueprintEditorUtils::AddFunctionGraph(WidgetBlueprint, FunctionGraph, /*bIsUserCreated*/ true, Signature);
		GetDefault<UEdGraphSchema_K2>()->AddExtraFunctionFlags(FunctionGraph, FUNC_BlueprintPure);
		FunctionName = FunctionGraph->GetFName();

		UFunction* Function = WidgetBlueprint->SkeletonGeneratedClass ? WidgetBlueprint->SkeletonGeneratedClass->FindFunctionByName(FunctionName) : nullptr;
		if (!Function)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("CreatePropertyBindingFunction: The function '%s' was created but not found on the skeleton class."), *FunctionName.ToString()));
			return NAME_None;
		}

		TArray<FFieldVariant> SourceChain;
		SourceChain.Add(FFieldVariant(Function));
		UE::UMGEditor::Private::SetPropertyBinding(*WidgetBlueprint, *Widget, PropertyName, SourceChain);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return FunctionName;
}

bool UWidgetBlueprintEditorSubsystem::RemovePropertyBinding(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, FName PropertyName)
{
	if (!WidgetBlueprint || !Widget || PropertyName.IsNone())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("RemovePropertyBinding: WidgetBlueprint, Widget and PropertyName are required."));
		return false;
	}

	FDelegateEditorBinding Key;
	Key.ObjectName = Widget->GetName();
	Key.PropertyName = PropertyName;
	if (!WidgetBlueprint->Bindings.Contains(Key))
	{
		return false;
	}

	{
		const FScopedTransaction Transaction(LOCTEXT("RemovePropertyBindingTransaction", "Remove Binding"));
		WidgetBlueprint->Modify();
		WidgetBlueprint->Bindings.Remove(Key);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return true;
}

FUMGWidgetInfo UWidgetBlueprintEditorSubsystem::CreateAndAddWidget(UWidgetBlueprint* WidgetBlueprint, TSubclassOf<UWidget> WidgetClass, const FString& WidgetDisplayName, UWidget* ParentWidget, int32 ChildIndex)
{
	FUMGWidgetInfo EmptyInfo;

	if (!WidgetBlueprint || !WidgetClass.Get())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CreateAndAddWidget: WidgetBlueprint and WidgetClass is required."));
		return EmptyInfo;
	}

	if (!UE::PropertyEditor::IsClassAllowed(WidgetClass))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateAndAddWidget: WidgetClass '%s' is not permitted in this project."), *WidgetClass->GetName()));
		return EmptyInfo;
	}

	FText OutErrorMessage;

	UWidget* NewWidget = UE::UMGEditor::Private::ConstructWidgetInstance(WidgetBlueprint, WidgetClass, OutErrorMessage);

	if (!NewWidget)
	{
		if (!OutErrorMessage.IsEmpty())
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("CreateAndAddWidget: '%s'."), *OutErrorMessage.ToString()));
		}
		else
		{
			UKismetSystemLibrary::RaiseScriptError(TEXT("CreateAndAddWidget: Failed to construct widget."));
		}

		return EmptyInfo;
	}

	OutErrorMessage = FText::GetEmpty();
	if (!UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(WidgetBlueprint, NewWidget, FText::FromString(WidgetDisplayName), OutErrorMessage))
	{
		UWidgetBlueprintEditorSubsystem::RemoveTransientWidgetFromTree(WidgetBlueprint, NewWidget);

		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateAndAddWidget: '%s'."), *OutErrorMessage.ToString()));
		return EmptyInfo;
	}

	if (!UWidgetBlueprintEditorSubsystem::AddWidget(WidgetBlueprint, NewWidget, ParentWidget, ChildIndex, OutErrorMessage))
	{
		UWidgetBlueprintEditorSubsystem::RemoveTransientWidgetFromTree(WidgetBlueprint, NewWidget);

		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CreateAndAddWidget: '%s'."), *OutErrorMessage.ToString()));
		return EmptyInfo;
	}

	if (!UWidgetBlueprintEditorSubsystem::RenameWidgetInternal(WidgetBlueprint, NewWidget, WidgetDisplayName))
	{
		OutErrorMessage = FText::GetEmpty();
		UWidgetBlueprintEditorSubsystem::RemoveWidget(WidgetBlueprint, NewWidget, OutErrorMessage);

			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("CreateAndAddWidget: Failed to name widget to '%s'. Deleting the widget."), *WidgetDisplayName));
		return EmptyInfo;
	}

	UPanelWidget* ActualParent = NewWidget->GetParent();
	return UWidgetBlueprintEditorSubsystem::GetWidgetInfo(NewWidget, ActualParent);
}

FUMGWidgetInfo UWidgetBlueprintEditorSubsystem::SetNamedSlotContent(UWidgetBlueprint* WidgetBlueprint, FName SlotName, TSubclassOf<UWidget> WidgetClass, FName WidgetName, UWidget* HostWidget)
{
	FUMGWidgetInfo EmptyInfo;

	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetNamedSlotContent: WidgetBlueprint is required."));
		return EmptyInfo;
	}

	if (SlotName.IsNone() || !WidgetClass || WidgetName.IsNone())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetNamedSlotContent: SlotName, WidgetClass, and WidgetName are required."));
		return EmptyInfo;
	}

	if (!UE::PropertyEditor::IsClassAllowed(WidgetClass))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetNamedSlotContent: WidgetClass '%s' is not permitted in this project."), *WidgetClass->GetName()));
		return EmptyInfo;
	}

	if (WidgetClass->HasAnyClassFlags(CLASS_Abstract))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetNamedSlotContent: '%s' is abstract and cannot be instantiated."), *WidgetClass->GetName()));
		return EmptyInfo;
	}

	if (UE::UMGEditor::Private::IsParentClassPropertyName(WidgetBlueprint, WidgetName))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetNamedSlotContent: '%s' conflicts with a C++ property on the parent class."), *WidgetName.ToString()));
		return EmptyInfo;
	}

	UWidgetTree* WidgetTree = WidgetBlueprint->WidgetTree;
	if (!WidgetTree)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetNamedSlotContent: WidgetBlueprint has no WidgetTree."));
		return EmptyInfo;
	}

	INamedSlotInterface* SlotHost = nullptr;
	TArray<FName> AvailableSlotNames;
	if (!HostWidget)
	{
		SlotHost = WidgetTree;
		AvailableSlotNames = WidgetBlueprint->GetInheritedAvailableNamedSlots();
	}
	else
	{
		if (WidgetTree->FindWidget(HostWidget->GetFName()) != HostWidget)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("SetNamedSlotContent: HostWidget '%s' does not belong to WidgetBlueprint '%s'. The passed host must be in the widget blueprint's tree."), *HostWidget->GetName(), *WidgetBlueprint->GetName()));
			return EmptyInfo;
		}

		SlotHost = Cast<INamedSlotInterface>(HostWidget);
		if (!SlotHost)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("SetNamedSlotContent: HostWidget '%s' (%s) does not implement INamedSlotInterface."),
				*HostWidget->GetName(), *HostWidget->GetClass()->GetName()));
			return EmptyInfo;
		}
		SlotHost->GetSlotNames(AvailableSlotNames);
	}

	// SetContentForSlot does not validate SlotName, so an unknown name leaves an orphaned widget or a dangling binding.
	if (!AvailableSlotNames.Contains(SlotName))
	{
		if (HostWidget)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("SetNamedSlotContent: named slot '%s' does not exist on HostWidget '%s'."),
				*SlotName.ToString(), *HostWidget->GetName()));
		}
		else
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("SetNamedSlotContent: named slot '%s' does not exist on the widget blueprint."),
				*SlotName.ToString()));
		}
		return EmptyInfo;
	}

	// If widget already exists in the tree, reparent it into the named slot
	UWidget* ExistingWidget = WidgetTree->FindWidget(WidgetName);
	if (ExistingWidget)
	{
		if (HostWidget && !UWidgetBlueprintEditorSubsystem::IsParentChildCycleFree(WidgetBlueprint, ExistingWidget, HostWidget))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("SetNamedSlotContent: widget '%s' cannot be placed inside itself or one of its descendants."), *WidgetName.ToString()));
			return EmptyInfo;
		}

		UWidgetBlueprintEditorSubsystem::MoveContentToNamedSlot(WidgetBlueprint, SlotHost, SlotName, ExistingWidget);

		FUMGWidgetInfo ExistingInfo = UWidgetBlueprintEditorSubsystem::GetWidgetInfo(ExistingWidget, nullptr);
		ExistingInfo.NamedSlotHost = HostWidget;
		return ExistingInfo;
	}

	FString WidgetNameString = WidgetName.ToString();
	FText OutErrorMessage = FText::GetEmpty();

	UWidget* NewWidget = UE::UMGEditor::Private::ConstructWidgetInstance(WidgetBlueprint, WidgetClass, OutErrorMessage);

	if (!NewWidget)
	{
		if (!OutErrorMessage.IsEmpty())
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("SetNamedSlotContent: '%s'."), *OutErrorMessage.ToString()));
		}
		else
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("SetNamedSlotContent: Failed to construct widget '%s'."), *WidgetNameString));
		}
		return EmptyInfo;
	}

	OutErrorMessage = FText::GetEmpty();
	if (!UWidgetBlueprintEditorSubsystem::VerifyWidgetRename(WidgetBlueprint, NewWidget, FText::FromString(WidgetNameString), OutErrorMessage))
	{
		UWidgetBlueprintEditorSubsystem::RemoveTransientWidgetFromTree(WidgetBlueprint, NewWidget);

		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetNamedSlotContent: '%s'."), *OutErrorMessage.ToString()));
		return EmptyInfo;
	}

	UWidgetBlueprintEditorSubsystem::AddNewContentToNamedSlot(WidgetBlueprint, SlotHost, SlotName, NewWidget);

	if (!UWidgetBlueprintEditorSubsystem::RenameWidgetInternal(WidgetBlueprint, NewWidget, WidgetNameString))
	{
		OutErrorMessage = FText::GetEmpty();
		UWidgetBlueprintEditorSubsystem::RemoveWidget(WidgetBlueprint, NewWidget, OutErrorMessage);

		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetNamedSlotContent: Failed to name widget to '%s'. Deleting the widget."), *WidgetNameString));
		return EmptyInfo;
	}

	FUMGWidgetInfo NewInfo = UWidgetBlueprintEditorSubsystem::GetWidgetInfo(NewWidget, nullptr);
	NewInfo.NamedSlotHost = HostWidget;
	return NewInfo;

}

// ============================================================================
// Thumbnail
// ============================================================================

UTexture2D* UWidgetBlueprintEditorSubsystem::CaptureWidgetThumbnail(UWidgetBlueprint* WidgetBlueprint)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("CaptureWidgetThumbnail: WidgetBlueprint is required.")));
		return nullptr;
	}

	if (!WidgetBlueprint->GeneratedClass)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("CaptureWidgetThumbnail: '%s' has no generated class. Compile it first."), *WidgetBlueprint->GetName()));

		return nullptr;
	}

	if (!FSlateApplication::IsInitialized() || !FApp::CanEverRender())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CaptureWidgetThumbnail: Rendering is unavailable in a commandlet or with -nullrhi."));

		return nullptr;
	}

	UUserWidget* PreviewWidget = Private::CreateUserWidgetForImage(WidgetBlueprint);
	ON_SCOPE_EXIT
	{
		FWidgetBlueprintEditorUtils::DestroyUserWidget(PreviewWidget);
	};

	UTextureRenderTarget2D* RenderTarget2D = NewObject<UTextureRenderTarget2D>();
	const TOptional<FWidgetBlueprintEditorUtils::FWidgetThumbnailProperties> ScaleAndOffset =
		FWidgetBlueprintEditorUtils::DrawSWidgetInRenderTargetForThumbnail(
			PreviewWidget, RenderTarget2D, FVector2D(256.f, 256.f), TOptional<FVector2D>(), EThumbnailPreviewSizeMode::MatchDesignerMode);
	if (!ScaleAndOffset.IsSet())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("CaptureWidgetThumbnail: The preview could not be drawn.")));

		return nullptr;
	}

	FImage Image;
	if (!FImageUtils::GetRenderTargetImage(RenderTarget2D, Image))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("CaptureWidgetThumbnail: The drawn preview could not be read back.")));

		return nullptr;
	}

	FWidgetBlueprintEditorUtils::SetImageAsAssetThumbnail(WidgetBlueprint, Image);
	return WidgetBlueprint->ThumbnailImage;
}

// ============================================================================
// Query
// ============================================================================

FUMGWidgetTreeInfo UWidgetBlueprintEditorSubsystem::GetWidgets(UWidgetBlueprint* WidgetBlueprint)
{
	FUMGWidgetTreeInfo Result;

	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetWidgets: WidgetBlueprint is required."));
		return Result;
	}

	if (!WidgetBlueprint->WidgetTree)
	{
		return Result;
	}

	UWidgetTree* WidgetTree = WidgetBlueprint->WidgetTree;
	// A child of a Widget Blueprint has no root of its own; its layout is the parent's tree.
	const UWidgetBlueprint* TreeOwner = FindWidgetTreeOwningBlueprint(WidgetBlueprint);
	UWidgetTree* LayoutTree = TreeOwner->WidgetTree;

	Result.Info.ParentClass = TSubclassOf<UUserWidget>(WidgetBlueprint->ParentClass);

	if (LayoutTree->RootWidget)
	{
		Result.Info.RootWidgetClass = LayoutTree->RootWidget->GetClass();
	}

	const TMap<FName, UWidget*> InheritedSlotContent = Private::CollectInheritedNamedSlotContent(WidgetBlueprint, TreeOwner);
	if (LayoutTree->RootWidget)
	{
		UE::UMGEditor::Private::CollectWidgets(LayoutTree->RootWidget, nullptr, nullptr, WidgetBlueprint, InheritedSlotContent, Result.Widgets);
	}

	// Collect inherited named slot content. Content filling a slot in a parent Widget Blueprint's layout was
	// already collected in place above; content whose slot no longer exists there is still listed.
	for (const auto& Binding : WidgetTree->NamedSlotBindings)
	{
		const bool bCollectedInPlace = Result.Widgets.ContainsByPredicate([&Binding](const FUMGWidgetInfo& Info)
		{
			return Info.Widget == Binding.Value;
		});
		if (Binding.Value && !bCollectedInPlace)
		{
			UE::UMGEditor::Private::CollectWidgets(Binding.Value, nullptr, nullptr, WidgetBlueprint, InheritedSlotContent, Result.Widgets);
		}
	}

	// Collect any remaining widgets not reached by the tree walk (e.g. named slot
	// content on inherited C++ host widgets outside the panel hierarchy).
	TSet<UWidget*> Visited;
	for (const FUMGWidgetInfo& Info : Result.Widgets)
	{
		Visited.Add(Info.Widget.Get());
	}
	LayoutTree->ForEachWidget([&](UWidget* Widget)
	{
		if (Widget && !Visited.Contains(Widget))
		{
			FUMGWidgetInfo Info;
			Info.Widget = Widget;
			Info.Parent = Widget->GetParent();
			Info.Slot = Widget->Slot;
			Info.WidgetClassPath = UE::UMGEditor::Private::GetResolvableClassPath(Widget->GetClass());
			Info.WidgetName = Widget->GetFName();
			Info.bInherited = UE::UMGEditor::Private::IsInheritedWidget(WidgetBlueprint, Widget);
			Info.bIsVariable = Widget->bIsVariable;
			Info.VariableCategory = Widget->GetCategoryName();
			Result.Widgets.Add(MoveTemp(Info));
		}
	});

	// Placeholder entries (null Widget) for BindWidget properties declared in C++ but not yet in the tree.
	// Skipped when the tree is empty (uninitialized blueprint).
	TSet<FName> WidgetNamesInTree;
	for (const FUMGWidgetInfo& Info : Result.Widgets)
	{
		WidgetNamesInTree.Add(Info.WidgetName);
	}
	if (LayoutTree->RootWidget && WidgetBlueprint->ParentClass)
	{
		UClass* ParentClass = WidgetBlueprint->ParentClass;
		for (TFieldIterator<FObjectProperty> It(ParentClass, EFieldIteratorFlags::IncludeSuper); It; ++It)
		{
			if (It->PropertyClass && It->PropertyClass->IsChildOf(UWidget::StaticClass())
				&& (It->HasMetaData(TEXT("BindWidget")) || It->HasMetaData(TEXT("BindWidgetOptional"))))
			{
				FName PropName = It->GetFName();
				if (!WidgetNamesInTree.Contains(PropName))
				{
					FUMGWidgetInfo Placeholder;
					Placeholder.WidgetClassPath = FSoftClassPath(It->PropertyClass);
					Placeholder.WidgetName = PropName;
					Placeholder.bInherited = true;
					Result.Widgets.Add(MoveTemp(Placeholder));
				}
			}
		}
	}

	// Populate UIComponents for each widget from the extension of the blueprint that owns it; an inherited
	// widget's components live on its parent blueprint.
	for (FUMGWidgetInfo& WidgetInfo : Result.Widgets)
	{
		if (!WidgetInfo.Widget)
		{
			continue;
		}
		const UWidgetBlueprint* ComponentOwner = WidgetInfo.Widget->GetTypedOuter<UWidgetBlueprint>();
		if (UUIComponentWidgetBlueprintExtension* Ext = UWidgetBlueprintExtension::GetExtension<UUIComponentWidgetBlueprintExtension>(ComponentOwner ? ComponentOwner : WidgetBlueprint))
		{
			for (UUIComponent* Comp : Ext->GetComponentsFor(WidgetInfo.Widget.Get()))
			{
				if (Comp)
				{
					FUMGUIComponentInfo CompInfo;
					CompInfo.Component = Comp;
					CompInfo.ComponentClassPath = UE::UMGEditor::Private::GetResolvableClassPath(Comp->GetClass());
					WidgetInfo.UIComponents.Add(MoveTemp(CompInfo));
				}
			}
		}
	}

	Result.Info.WidgetCount = Result.Widgets.Num();
	for (const FUMGWidgetInfo& WidgetInfo : Result.Widgets)
	{
		if (WidgetInfo.bInherited)
		{
			Result.Info.InheritedWidgetCount++;
		}
	}

	Result.Info.NamedSlotCount = WidgetTree->NamedSlotBindings.Num();
	WidgetTree->ForEachWidget([&](UWidget* Widget)
	{
		if (INamedSlotInterface* SlotHost = Cast<INamedSlotInterface>(Widget))
		{
			TArray<FName> SlotNames;
			SlotHost->GetSlotNames(SlotNames);
			for (const FName& SlotName : SlotNames)
			{
				if (SlotHost->GetContentForSlot(SlotName))
				{
					Result.Info.NamedSlotCount++;
				}
			}
		}
	});

	return Result;
}

TArray<FUMGNamedSlotEntry> UWidgetBlueprintEditorSubsystem::GetNamedSlots(UWidgetBlueprint* WidgetBlueprint)
{
	TArray<FUMGNamedSlotEntry> Result;

	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetNamedSlots: WidgetBlueprint is required."));
		return Result;
	}

	if (!WidgetBlueprint->WidgetTree)
	{
		return Result;
	}

	UWidgetTree* WidgetTree = WidgetBlueprint->WidgetTree;

	// Read inherited slot content from the live tree, not the generated class, so uncompiled edits show.
	for (const FName& SlotName : WidgetBlueprint->GetInheritedAvailableNamedSlots())
	{
		FUMGNamedSlotEntry Entry;
		Entry.SlotName = SlotName;
		// HostWidget nullptr = inherited from parent class
		Entry.ContentWidget = WidgetTree->GetContentForSlot(SlotName);
		Result.Add(MoveTemp(Entry));
	}

	// Named slots on widget instances in the tree
	WidgetTree->ForEachWidget([&](UWidget* Widget)
	{
		if (INamedSlotInterface* SlotHost = Cast<INamedSlotInterface>(Widget))
		{
			TArray<FName> SlotNames;
			SlotHost->GetSlotNames(SlotNames);
			for (const FName& SlotName : SlotNames)
			{
				if (UWidget* Content = SlotHost->GetContentForSlot(SlotName))
				{
					FUMGNamedSlotEntry Entry;
					Entry.SlotName = SlotName;
					Entry.HostWidget = Widget;
					Entry.ContentWidget = Content;
					Result.Add(MoveTemp(Entry));
				}
			}
		}
	});

	return Result;
}

FWidgetReplacementReport UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(UWidgetBlueprint* WidgetBlueprint, UWidget* WidgetToReplace, TSubclassOf<UWidget> TemplateClass)
{
	FWidgetReplacementReport Report;

	if (!WidgetBlueprint || !WidgetToReplace || !TemplateClass)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("ReplaceWidgetWithTemplate: WidgetBlueprint, WidgetToReplace, and TemplateClass must all be valid."));
		return Report;
	}

	if (!UE::PropertyEditor::IsClassAllowed(TemplateClass))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("ReplaceWidgetWithTemplate: TemplateClass '%s' is not permitted in this project."), *TemplateClass->GetName()));
		return Report;
	}

	// Public members with no compatible counterpart on the new class, and the subset the blueprint references.
	UClass* OldClass = WidgetToReplace->GetClass();
	const FName OriginalName = WidgetToReplace->GetFName();

	UE::UMGEditor::Private::CollectUnmatchedMembers(OldClass, TemplateClass, Report.UnmatchedProperties, Report.UnmatchedFunctions);

	TSet<FName> ReferencedProperties;
	TSet<FName> ReferencedFunctions;
	UE::UMGEditor::Private::CollectReferencedMembers(WidgetBlueprint, OldClass, OriginalName, ReferencedProperties, ReferencedFunctions);

	for (const FWidgetUnmatchedMember& UnmatchedProperty : Report.UnmatchedProperties)
	{
		if (ReferencedProperties.Contains(UnmatchedProperty.Name))
		{
			Report.UnmatchedReferencedProperties.Add(UnmatchedProperty);
		}
	}
	for (const FWidgetUnmatchedMember& UnmatchedFunction : Report.UnmatchedFunctions)
	{
		if (ReferencedFunctions.Contains(UnmatchedFunction.Name))
		{
			Report.UnmatchedReferencedFunctions.Add(UnmatchedFunction);
		}
	}

	// Not a hard fail: callers may replace first and remap references to differently named members afterwards.
	if (Report.UnmatchedReferencedProperties.Num() > 0 || Report.UnmatchedReferencedFunctions.Num() > 0)
	{
		TArray<FString> Lines;
		Lines.Reserve(Report.UnmatchedReferencedProperties.Num() + Report.UnmatchedReferencedFunctions.Num() + 2);

		if (Report.UnmatchedReferencedProperties.Num() > 0)
		{
			Lines.Add(FString::Printf(TEXT("Properties (%d):"), Report.UnmatchedReferencedProperties.Num()));
			for (const FWidgetUnmatchedMember& Member : Report.UnmatchedReferencedProperties)
			{
				Lines.Add(FString::Printf(TEXT("  - %s: %s"), *Member.Name.ToString(), *Member.Reason.ToString()));
			}
		}
		if (Report.UnmatchedReferencedFunctions.Num() > 0)
		{
			Lines.Add(FString::Printf(TEXT("Functions (%d):"), Report.UnmatchedReferencedFunctions.Num()));
			for (const FWidgetUnmatchedMember& Member : Report.UnmatchedReferencedFunctions)
			{
				Lines.Add(FString::Printf(TEXT("  - %s: %s"), *Member.Name.ToString(), *Member.Reason.ToString()));
			}
		}

		Report.MissingReferencesWarning = FText::Format(
			NSLOCTEXT("UMGToolSet", "ReplaceWidgetWithTemplate_UnmatchedReferencedMembers",
				"Warning on replacing widget '{0}' with class '{1}': {2} member(s) referenced by the blueprint have no compatible counterpart on the new class. Remove or update those references, otherwise the widget blueprint won't compile.\n\n{3}"),
			FText::FromName(OriginalName),
			FText::FromString(TemplateClass->GetName()),
			FText::AsNumber(Report.UnmatchedReferencedProperties.Num() + Report.UnmatchedReferencedFunctions.Num()),
			FText::FromString(FString::Join(Lines, TEXT("\n"))));

		UE_LOGF(LogUMGEditor, Warning, "%ls", *Report.MissingReferencesWarning.ToString());
	}

	FText ReplaceError;
	if (!UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithTemplate(WidgetBlueprint, WidgetToReplace, TemplateClass, ReplaceError))
	{
		UKismetSystemLibrary::RaiseScriptError(ReplaceError.ToString());
		return Report;
	}

	Report.bSuccess = true;
	return Report;
}

bool UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(UWidgetBlueprint* WidgetBlueprint, UWidget* WidgetToReplace, FName NamedSlot, bool bWarnAndAskUser)
{
	const FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType DeleteWarningType = bWarnAndAskUser
		? FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::WarnAndAskUser
		: FWidgetBlueprintEditorUtils::EDeleteWidgetWarningType::DeleteSilently;

	FText OutErrorMessage;
	if (!UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithNamedSlot(WidgetBlueprint, WidgetToReplace, NamedSlot, DeleteWarningType, OutErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(OutErrorMessage.ToString());
		return false;
	}
	return true;
}

bool UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(UWidgetBlueprint* WidgetBlueprint, UWidget* WidgetToReplace)
{
	FText OutErrorMessage;
	if (!UWidgetBlueprintEditorSubsystem::ReplaceWidgetWithChild(WidgetBlueprint, WidgetToReplace, OutErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(OutErrorMessage.ToString());
		return false;
	}
	return true;
}

namespace UE::UMGEditor::Private
{
	/** The widgets the compiler matches to BindWidget properties: the nearest blueprint with source widgets, then its parent blueprint's. */
	TArray<UWidget*> GetBindableSourceWidgets(UWidgetBlueprint* WidgetBlueprint)
	{
		TArray<UWidget*> Widgets;
		UWidgetBlueprint* WidgetBPToScan = WidgetBlueprint;
		while (WidgetBPToScan != nullptr)
		{
			Widgets = WidgetBPToScan->GetAllSourceWidgets();
			WidgetBPToScan = WidgetBPToScan->ParentClass && WidgetBPToScan->ParentClass->ClassGeneratedBy ? Cast<UWidgetBlueprint>(WidgetBPToScan->ParentClass->ClassGeneratedBy) : nullptr;
			if (Widgets.Num() != 0)
			{
				if (WidgetBPToScan != nullptr)
				{
					Widgets.Append(WidgetBPToScan->GetAllSourceWidgets());
				}
				break;
			}
		}
		return Widgets;
	}

	/** The animations of the blueprint and of every parent widget blueprint. */
	TArray<UWidgetAnimation*> GetBindableSourceAnimations(UWidgetBlueprint* WidgetBlueprint)
	{
		TArray<UWidgetAnimation*> WidgetAnimations;
		UWidgetBlueprint* WidgetBPToScan = WidgetBlueprint;
		while (WidgetBPToScan != nullptr)
		{
			WidgetAnimations.Append(WidgetBPToScan->Animations);
			WidgetBPToScan = WidgetBPToScan->ParentClass && WidgetBPToScan->ParentClass->ClassGeneratedBy ? Cast<UWidgetBlueprint>(WidgetBPToScan->ParentClass->ClassGeneratedBy) : nullptr;
		}
		return WidgetAnimations;
	}
} // namespace UE::UMGEditor::Private

TArray<FUMGBindWidgetRequirement> UWidgetBlueprintEditorSubsystem::GetBindWidgetRequirements(UWidgetBlueprint* WidgetBlueprint)
{
	TArray<FUMGBindWidgetRequirement> Result;
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetBindWidgetRequirements: WidgetBlueprint is required."));
		return Result;
	}

	const TArray<UWidget*> AllWidgets = UE::UMGEditor::Private::GetBindableSourceWidgets(WidgetBlueprint);
	const TArray<UWidgetAnimation*> AllWidgetAnimations = UE::UMGEditor::Private::GetBindableSourceAnimations(WidgetBlueprint);

	TSet<FName> ProcessedPropertyNames;

	auto ProcessBindWidgetProperties = [&Result, &AllWidgets, &AllWidgetAnimations, &ProcessedPropertyNames](UClass* ClassToScan, EFieldIterationFlags IterationFlags)
	{
		if (!ClassToScan)
		{
			return;
		}

		for (FObjectProperty* WidgetProperty : TFieldRange<FObjectProperty>(ClassToScan, IterationFlags))
		{
			if (ProcessedPropertyNames.Contains(WidgetProperty->GetFName()))
			{
				continue;
			}

			const bool bIsWidgetProperty = WidgetProperty->PropertyClass->IsChildOf(UWidget::StaticClass());
			const bool bIsAnimationProperty = !bIsWidgetProperty && WidgetProperty->PropertyClass->IsChildOf(UWidgetAnimation::StaticClass());

			bool bIsOptional = false;
			if ((bIsWidgetProperty && FWidgetBlueprintEditorUtils::IsBindWidgetProperty(WidgetProperty, bIsOptional))
				|| (bIsAnimationProperty && FWidgetBlueprintEditorUtils::IsBindWidgetAnimProperty(WidgetProperty, bIsOptional)))
			{
				ProcessedPropertyNames.Add(WidgetProperty->GetFName());

				FUMGBindWidgetRequirement& Requirement = Result.AddDefaulted_GetRef();
				Requirement.PropertyName = WidgetProperty->GetFName();
				Requirement.RequiredClass = WidgetProperty->PropertyClass;
				Requirement.DeclaringClass = WidgetProperty->GetOwnerClass();
				Requirement.bIsAnimation = bIsAnimationProperty;
				Requirement.bIsOptional = bIsOptional;

				const UObject* BoundObject = nullptr;
				if (bIsWidgetProperty)
				{
					UWidget* const* FoundWidget = AllWidgets.FindByPredicate([WidgetProperty](const UWidget* Widget) { return Widget->GetFName() == WidgetProperty->GetFName(); });
					BoundObject = FoundWidget ? *FoundWidget : nullptr;
				}
				else
				{
					UWidgetAnimation* const* FoundAnimation = AllWidgetAnimations.FindByPredicate([WidgetProperty](const UWidgetAnimation* Animation) { return Animation->GetFName() == WidgetProperty->GetFName(); });
					BoundObject = FoundAnimation ? *FoundAnimation : nullptr;
				}
				Requirement.bIsBound = BoundObject != nullptr;
				Requirement.bIsCorrectClass = BoundObject && BoundObject->IsA(WidgetProperty->PropertyClass);
			}
		}
	};

	ProcessBindWidgetProperties(WidgetBlueprint->ParentClass, EFieldIterationFlags::IncludeSuper);
	ProcessBindWidgetProperties(WidgetBlueprint->SkeletonGeneratedClass, EFieldIterationFlags::None);

	return Result;
}

TArray<FSoftObjectPath> UWidgetBlueprintEditorSubsystem::ListWidgetBlueprints(const FString& FolderPath)
{
	TArray<FSoftObjectPath> Result;

	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();

	FARFilter Filter;
	Filter.ClassPaths.Add(UWidgetBlueprint::StaticClass()->GetClassPathName());
	Filter.bRecursivePaths = true;
	Filter.bRecursiveClasses = true;

	FString NormalizedPath = FolderPath;
	if (!NormalizedPath.StartsWith(TEXT("/")))
	{
		NormalizedPath = TEXT("/") + NormalizedPath;
	}
	if (!NormalizedPath.EndsWith(TEXT("/")))
	{
		NormalizedPath += TEXT("/");
	}
	Filter.PackagePaths.Add(FName(*NormalizedPath));

	TArray<FAssetData> AssetDataList;
	if (IsGarbageCollectingAndLockingUObjectHashTables())
	{
		// Removing the save restriction for this find does not help while garbage collection holds the object hash lock.
		UKismetSystemLibrary::RaiseScriptError(TEXT("Widget blueprints cannot be listed while garbage collection is running; retry when it finishes"));
		return Result;
	}
	{
		// The registry query finds in-memory assets by class, which is banned while a package is saving; the results are only read.
		UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
		AssetRegistry.GetAssets(Filter, AssetDataList);
	}

	for (const FAssetData& AssetData : AssetDataList)
	{
		Result.Add(AssetData.GetSoftObjectPath());
	}

	return Result;
}

FUMGWidgetClassSources UWidgetBlueprintEditorSubsystem::GetWidgetClassSources(const UWidgetEditingProjectSettings& Settings)
{
	FUMGWidgetClassSources Sources;
	GetDerivedClasses(UWidget::StaticClass(), Sources.LoadedClasses);
	TSet<FName> ProcessedPackages;
	for (const UClass* Class : Sources.LoadedClasses)
	{
		ProcessedPackages.Add(Class->GetPackage()->GetFName());
	}

	const FAssetRegistryModule* AssetRegistryModule = FModuleManager::GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry"));
	if (!AssetRegistryModule)
	{
		return Sources;
	}

	TArray<FAssetData> ClassAssets;
	UAssetRegistryHelpers::GetDerivedClassAssetData({ UWidget::StaticClass()->GetClassPathName() }, ClassAssets);
	for (FAssetData& ClassAsset : ClassAssets)
	{
		bool bIsAlreadyProcessed = false;
		ProcessedPackages.Add(ClassAsset.PackageName, &bIsAlreadyProcessed);
		if (!bIsAlreadyProcessed)
		{
			Sources.UnloadedClassAssets.Add(MoveTemp(ClassAsset));
		}
	}

	// GetDerivedClassAssetData does not find loose cooked classes, and this search takes more than 500ms in a large project.
	if (Settings.bUseEditorConfigPaletteFiltering)
	{
		AssetRegistryModule->Get().GetAssetsByClass(
			UBlueprintGeneratedClass::StaticClass()->GetClassPathName(), Sources.UnloadedGeneratedClassAssets, /*bSearchSubClasses*/ true);
		Sources.UnloadedGeneratedClassAssets.RemoveAll([](const FAssetData& ClassAsset) { return ClassAsset.IsAssetLoaded(); });
	}

	return Sources;
}

TArray<FUMGWidgetClassEntry> UWidgetBlueprintEditorSubsystem::ListWidgetClasses(const FString& Filter)
{
	TArray<FUMGWidgetClassEntry> Result;

	const UWidgetEditingProjectSettings* Settings = FWidgetBlueprintEditorUtils::GetRelevantSettings(nullptr);
	const FUMGWidgetClassSources Sources = GetWidgetClassSources(*Settings);
	for (UClass* Class : Sources.LoadedClasses)
	{
		// REINST_ classes are flagged CLASS_NewerVersionExists.
		if (Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists)
			|| FKismetEditorUtilities::IsClassABlueprintSkeleton(Class))
		{
			continue;
		}

		if (!UE::PropertyEditor::IsClassAllowed(Class))
		{
			continue;
		}

		if (!Filter.IsEmpty() && !Class->GetName().Contains(Filter))
		{
			continue;
		}

		// The palette's check for loaded classes runs on every class, so the result does not depend on what was loaded before.
		if (Settings->bUseEditorConfigPaletteFiltering && !FWidgetBlueprintEditorUtils::IsUsableWidgetClass(Class, nullptr))
		{
			continue;
		}

		Result.Add(UE::UMGEditor::Private::MakeWidgetClassEntry(FWidgetTemplateClass(Class), FSoftClassPath(Class), *Class));
	}

	// A loose cooked class can be in both asset lists.
	TSet<FName> ListedPackages;
	auto AddUnloadedClass = [&Result, &Filter, &ListedPackages](const FAssetData& ClassAsset)
	{
		bool bIsAlreadyListed = false;
		ListedPackages.Add(ClassAsset.PackageName, &bIsAlreadyListed);
		if (bIsAlreadyListed)
		{
			return;
		}

		// A Blueprint asset names its generated class in a tag; a loose cooked class is the asset itself.
		FString GeneratedClassPath;
		const FSoftClassPath ClassPath(ClassAsset.GetTagValue(FBlueprintTags::GeneratedClassPath, GeneratedClassPath)
			? FPackageName::ExportTextPathToObjectPath(GeneratedClassPath)
			: ClassAsset.GetObjectPathString());
		if (!Filter.IsEmpty() && !ClassPath.GetAssetName().Contains(Filter))
		{
			return;
		}

		const TValueOrError<FWidgetBlueprintEditorUtils::FUsableWidgetClassResult, void> Usable =
			FWidgetBlueprintEditorUtils::IsUsableWidgetClass(ClassAsset, nullptr);
		if (Usable.HasError())
		{
			return;
		}

		Result.Add(UE::UMGEditor::Private::MakeWidgetClassEntry(
			FWidgetTemplateClass(ClassAsset, nullptr), ClassPath, *Usable.GetValue().NativeParentClass));
	};

	for (const FAssetData& ClassAsset : Sources.UnloadedClassAssets)
	{
		AddUnloadedClass(ClassAsset);
	}

	for (const FAssetData& ClassAsset : Sources.UnloadedGeneratedClassAssets)
	{
		AddUnloadedClass(ClassAsset);
	}

	return Result;
}

FUMGWidgetClassEntry UWidgetBlueprintEditorSubsystem::GetWidgetClassInfo(TSubclassOf<UWidget> WidgetClass)
{
	if (!WidgetClass)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetWidgetClassInfo: WidgetClass is required."));
		return FUMGWidgetClassEntry();
	}

	return UE::UMGEditor::Private::MakeWidgetClassEntry(FWidgetTemplateClass(WidgetClass), FSoftClassPath(WidgetClass.Get()), *WidgetClass.Get());
}

FUMGNavigationDoc UWidgetBlueprintEditorSubsystem::GetContainerWidgetNavigationDoc(TSubclassOf<UWidget> WidgetClass)
{
	if (!WidgetClass)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetContainerWidgetNavigationDoc: WidgetClass is required."));
		return FUMGNavigationDoc();
	}

	return UE::UMGEditor::Private::MakeNavigationDoc(WidgetClass.Get());
}

// ============================================================================
// Palette Favorites
// ============================================================================

TArray<FString> UWidgetBlueprintEditorSubsystem::GetPaletteFavorites()
{
	return GetDefault<UWidgetDesignerSettings>()->Favorites->GetFavorites();
}

void UWidgetBlueprintEditorSubsystem::AddPaletteFavorite(const FString& EntryName)
{
	if (EntryName.TrimStartAndEnd().IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("AddPaletteFavorite: EntryName is required."));
		return;
	}

	GetDefault<UWidgetDesignerSettings>()->Favorites->Add(EntryName);
}

void UWidgetBlueprintEditorSubsystem::RemovePaletteFavorite(const FString& EntryName)
{
	UWidgetPaletteFavorites* Favorites = GetDefault<UWidgetDesignerSettings>()->Favorites;
	if (!Favorites->GetFavorites().Contains(EntryName))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("RemovePaletteFavorite: '%s' is not a Palette favorite."), *EntryName));
		return;
	}

	Favorites->Remove(EntryName);
}

// ============================================================================
// Modification
// ============================================================================

FUMGWidgetInfo UWidgetBlueprintEditorSubsystem::MoveWidget(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, UPanelWidget* NewParent, int32 ChildIndex)
{
	if (!WidgetBlueprint || !Widget || !NewParent)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("MoveWidget: WidgetBlueprint and Widget and NewParent are required."));
		return FUMGWidgetInfo();
	}

	FText OutErrorMessage;
	if (!UWidgetBlueprintEditorSubsystem::MoveWidget(WidgetBlueprint, Widget, NewParent, ChildIndex, OutErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("MoveWidget: NewParent '%s' (%s) rejected widget '%s' at index %d. The provided error: '%s'"),
			*NewParent->GetName(), *NewParent->GetClass()->GetName(), *Widget->GetName(), ChildIndex, *OutErrorMessage.ToString()));
		return FUMGWidgetInfo();
	}

	return UWidgetBlueprintEditorSubsystem::GetWidgetInfo(Widget, NewParent);
}

bool UWidgetBlueprintEditorSubsystem::RemoveWidget(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget)
{
	FText OutErrorMessage;
	if (!UWidgetBlueprintEditorSubsystem::RemoveWidget(WidgetBlueprint, Widget, OutErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(OutErrorMessage.ToString());
		return false;
	}
	
	return true;
}

// ============================================================================
// Animations
// ============================================================================

namespace UE::UMGEditor::Private
{
	bool ValidateBlueprintAnimation(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, const TCHAR* FunctionName)
	{
		if (!WidgetBlueprint || !Animation)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: WidgetBlueprint and Animation are required."), FunctionName));
			return false;
		}

		if (GEditor->IsPlayingSessionInEditor())
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: Not supported during PIE."), FunctionName));
			return false;
		}

		if (!WidgetBlueprint->Animations.Contains(Animation))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: '%s' is not an animation of '%s'."), FunctionName, *Animation->GetName(), *WidgetBlueprint->GetName()));
			return false;
		}
		return true;
	}

	bool IsValidWidgetAnimationLength(float LengthSeconds)
	{
		return FMath::IsFinite(LengthSeconds) && LengthSeconds > 0.0f;
	}

	/** Sets the playback range to [0, LengthSeconds], keeping the end frame inclusive as the Animations tab does. */
	void SetWidgetAnimationPlaybackLength(UMovieScene& MovieScene, float LengthSeconds)
	{
		const FFrameTime EndFrame = LengthSeconds * MovieScene.GetTickResolution();
		MovieScene.SetPlaybackRange(TRange<FFrameNumber>(FFrameNumber(0), EndFrame.FrameNumber + 1));
	}

	FWidgetAnimationInfo MakeWidgetAnimationInfo(UWidgetAnimation* Animation)
	{
		FWidgetAnimationInfo Info;
		if (!Animation)
		{
			return Info;
		}

		Info.Animation = Animation;
		Info.AnimationName = Animation->GetFName();
		Info.DisplayLabel = Animation->GetDisplayLabel();
		if (const UMovieScene* MovieScene = Animation->GetMovieScene())
		{
			const TRange<FFrameNumber> PlaybackRange = MovieScene->GetPlaybackRange();
			Info.LengthSeconds = static_cast<float>(MovieScene->GetTickResolution().AsSeconds(PlaybackRange.GetUpperBoundValue() - PlaybackRange.GetLowerBoundValue()));
		}
		Info.BindingCount = Animation->GetBindings().Num();
		return Info;
	}

	/**
	 * Moves a redirector named AnimationName out of WidgetBlueprint when it was left behind by removing or renaming an RF_Public animation
	 * without REN_DontCreateRedirectors. Such a redirector is standalone, so it keeps reserving the name, and nothing can use it: an
	 * animation is never referenced from outside its Widget Blueprint.
	 */
	void MoveStaleAnimationRedirector(UWidgetBlueprint* WidgetBlueprint, const FString& AnimationName)
	{
		UObjectRedirector* Redirector = FindObject<UObjectRedirector>(WidgetBlueprint, *AnimationName, EFindObjectFlags::ExactClass);
		if (!Redirector)
		{
			return;
		}

		const UObject* Destination = Redirector->DestinationObject;
		const bool bIsStale = Destination == nullptr || (Destination->IsA<UWidgetAnimation>() && !Destination->IsIn(WidgetBlueprint));
		if (bIsStale)
		{
			Redirector->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional);
			Redirector->ClearFlags(RF_Public | RF_Standalone);
		}
	}
} // namespace UE::UMGEditor::Private

bool UWidgetBlueprintEditorSubsystem::VerifyWidgetAnimationRename(UWidgetBlueprint* WidgetBlueprint, const FString& NewAnimationName, FText& OutErrorMessage)
{
	if (NewAnimationName != SlugStringForValidName(NewAnimationName))
	{
		const FString InvalidCharacters = INVALID_OBJECTNAME_CHARACTERS;
		FString FoundInvalidCharacters;
		for (int32 StringIndex = 0; StringIndex < InvalidCharacters.Len(); ++StringIndex)
		{
			const FString CurrentInvalidCharacter = InvalidCharacters.Mid(StringIndex, 1);
			if (NewAnimationName.Contains(CurrentInvalidCharacter))
			{
				FoundInvalidCharacters += CurrentInvalidCharacter;
			}
		}

		OutErrorMessage = FText::Format(LOCTEXT("NameContainsInvalidCharacters", "The object name may not contain the following characters:  {0}"), FText::FromString(FoundInvalidCharacters));
		return false;
	}

	if (FindObject<UWidgetAnimation>(WidgetBlueprint, *NewAnimationName, EFindObjectFlags::ExactClass))
	{
		OutErrorMessage = LOCTEXT("NameInUseByAnimation", "An animation with this name already exists");
		return false;
	}

	UE::UMGEditor::Private::MoveStaleAnimationRedirector(WidgetBlueprint, NewAnimationName);

	const FName NewAnimationFName(*NewAnimationName);
	if (WidgetBlueprint->WidgetTree && WidgetBlueprint->WidgetTree->FindWidget<UWidget>(NewAnimationFName))
	{
		OutErrorMessage = LOCTEXT("NameInUseByWidget", "A widget with this name already exists");
		return false;
	}

	// Functions come from the open editor's preview, or from the generated class when no editor is open.
	const FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);
	const UUserWidget* PreviewWidget = BlueprintEditor ? BlueprintEditor->GetPreview() : nullptr;
	const UClass* ClassWithFunctions = PreviewWidget ? PreviewWidget->GetClass() : WidgetBlueprint->GeneratedClass.Get();
	if (ClassWithFunctions && ClassWithFunctions->FindFunctionByName(NewAnimationFName))
	{
		OutErrorMessage = LOCTEXT("NameInUseByFunction", "A function with this name already exists");
		return false;
	}

	// A BindWidgetAnim property of the parent class must be fulfilled by an animation of the same name.
	if (WidgetBlueprint->ParentClass)
	{
		const FProperty* Property = WidgetBlueprint->ParentClass->FindPropertyByName(NewAnimationFName);
		if (Property && FWidgetBlueprintEditorUtils::IsBindWidgetAnimProperty(Property))
		{
			return true;
		}
	}

	FKismetNameValidator Validator(WidgetBlueprint);
	const EValidatorResult ValidationResult = Validator.IsValid(NewAnimationName);
	if (ValidationResult != EValidatorResult::Ok)
	{
		OutErrorMessage = FText::FromString(FKismetNameValidator::GetErrorString(NewAnimationName, ValidationResult));
		return false;
	}

	return true;
}

UWidgetAnimation* UWidgetBlueprintEditorSubsystem::ConstructWidgetAnimation(UWidgetBlueprint* WidgetBlueprint, FName AnimationName, float LengthSeconds)
{
	UE::UMGEditor::Private::MoveStaleAnimationRedirector(WidgetBlueprint, AnimationName.ToString());
	UWidgetAnimation* NewAnimation = NewObject<UWidgetAnimation>(WidgetBlueprint, AnimationName, RF_Transactional);
	NewAnimation->SetDisplayLabel(AnimationName.ToString());

	UMovieScene* MovieScene = NewObject<UMovieScene>(NewAnimation, AnimationName, RF_Transactional);
	NewAnimation->MovieScene = MovieScene;
	MovieScene->SetDisplayRate(FFrameRate(GetDefault<UUMGEditorProjectSettings>()->DefaultWidgetAnimationFrameRate, 1));
	UE::UMGEditor::Private::SetWidgetAnimationPlaybackLength(*MovieScene, LengthSeconds);
	MovieScene->GetEditorData().WorkStart = 0.0;
	MovieScene->GetEditorData().WorkEnd = LengthSeconds;
	return NewAnimation;
}

void UWidgetBlueprintEditorSubsystem::SetWidgetAnimationName(UWidgetAnimation* Animation, const FString& NewName)
{
	if (UWidgetBlueprint* WidgetBlueprint = Animation->GetTypedOuter<UWidgetBlueprint>())
	{
		UE::UMGEditor::Private::MoveStaleAnimationRedirector(WidgetBlueprint, NewName);
	}

	// A redirector would keep reserving the old name, and nothing outside the Widget Blueprint can reference an animation.
	Animation->Modify();
	Animation->SetDisplayLabel(NewName);
	Animation->Rename(*NewName, nullptr, REN_DontCreateRedirectors);

	if (UMovieScene* MovieScene = Animation->GetMovieScene())
	{
		MovieScene->Modify();
		MovieScene->Rename(*NewName, nullptr, REN_DontCreateRedirectors);
	}
}

FWidgetAnimationInfo UWidgetBlueprintEditorSubsystem::CreateWidgetAnimation(UWidgetBlueprint* WidgetBlueprint, FName AnimationName, float LengthSeconds)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CreateWidgetAnimation: WidgetBlueprint is required."));
		return FWidgetAnimationInfo();
	}

	if (AnimationName.IsNone())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CreateWidgetAnimation: AnimationName is required."));
		return FWidgetAnimationInfo();
	}

	if (!UE::UMGEditor::Private::IsValidWidgetAnimationLength(LengthSeconds))
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CreateWidgetAnimation: LengthSeconds must be finite and > 0."));
		return FWidgetAnimationInfo();
	}

	FText ErrorMessage;
	if (!VerifyWidgetAnimationRename(WidgetBlueprint, AnimationName.ToString(), ErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("CreateWidgetAnimation: %s"), *ErrorMessage.ToString()));
		return FWidgetAnimationInfo();
	}

	UWidgetAnimation* NewAnimation = nullptr;
	{
		const FScopedTransaction Transaction(LOCTEXT("NewAnimation", "New Animation"));
		NewAnimation = ConstructWidgetAnimation(WidgetBlueprint, AnimationName, LengthSeconds);
		AddWidgetAnimation(WidgetBlueprint, NewAnimation);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return UE::UMGEditor::Private::MakeWidgetAnimationInfo(NewAnimation);
}

TArray<FWidgetAnimationInfo> UWidgetBlueprintEditorSubsystem::ListWidgetAnimations(UWidgetBlueprint* WidgetBlueprint)
{
	TArray<FWidgetAnimationInfo> Result;
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("ListWidgetAnimations: WidgetBlueprint is required."));
		return Result;
	}

	Result.Reserve(WidgetBlueprint->Animations.Num());
	for (UWidgetAnimation* Animation : WidgetBlueprint->Animations)
	{
		if (Animation)
		{
			Result.Add(UE::UMGEditor::Private::MakeWidgetAnimationInfo(Animation));
		}
	}
	return Result;
}

FWidgetAnimationInfo UWidgetBlueprintEditorSubsystem::FindWidgetAnimation(UWidgetBlueprint* WidgetBlueprint, FName AnimationName)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("FindWidgetAnimation: WidgetBlueprint is required."));
		return FWidgetAnimationInfo();
	}

	const TObjectPtr<UWidgetAnimation>* Found = WidgetBlueprint->Animations.FindByPredicate([AnimationName](const UWidgetAnimation* Animation)
	{
		return Animation && Animation->GetFName() == AnimationName;
	});
	return UE::UMGEditor::Private::MakeWidgetAnimationInfo(Found ? Found->Get() : nullptr);
}

bool UWidgetBlueprintEditorSubsystem::RenameWidgetAnimation(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, FName NewName)
{
	if (!UE::UMGEditor::Private::ValidateBlueprintAnimation(WidgetBlueprint, Animation, TEXT("RenameWidgetAnimation")))
	{
		return false;
	}

	if (NewName.IsNone())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("RenameWidgetAnimation: NewName is required."));
		return false;
	}

	const FName OldName = Animation->GetFName();
	if (OldName == NewName)
	{
		return true;
	}

	FText ErrorMessage;
	if (!VerifyWidgetAnimationRename(WidgetBlueprint, NewName.ToString(), ErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("RenameWidgetAnimation: %s"), *ErrorMessage.ToString()));
		return false;
	}

	{
		const FScopedTransaction Transaction(LOCTEXT("RenameAnimation", "Rename Animation"));
		SetWidgetAnimationName(Animation, NewName.ToString());
		WidgetBlueprint->OnVariableRenamed(OldName, NewName);
		FBlueprintEditorUtils::ReplaceVariableReferences(WidgetBlueprint, OldName, NewName);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return true;
}

bool UWidgetBlueprintEditorSubsystem::SetWidgetAnimationDisplayLabel(UWidgetAnimation* Animation, const FString& DisplayLabel)
{
	if (!Animation)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetWidgetAnimationDisplayLabel: Animation is required."));
		return false;
	}

	const FScopedTransaction Transaction(LOCTEXT("SetAnimDisplayLabel", "Set Widget Animation Display Label"));
	Animation->Modify();
	Animation->SetDisplayLabel(DisplayLabel);
	return true;
}

bool UWidgetBlueprintEditorSubsystem::SetWidgetAnimationLength(UWidgetAnimation* Animation, float LengthSeconds)
{
	if (!Animation)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetWidgetAnimationLength: Animation is required."));
		return false;
	}

	if (!UE::UMGEditor::Private::IsValidWidgetAnimationLength(LengthSeconds))
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetWidgetAnimationLength: LengthSeconds must be finite and > 0."));
		return false;
	}

	UMovieScene* MovieScene = Animation->GetMovieScene();
	if (!MovieScene)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetWidgetAnimationLength: Animation has no MovieScene."));
		return false;
	}

	const FScopedTransaction Transaction(LOCTEXT("SetAnimLength", "Set Widget Animation Length"));
	// Modifying the blueprint marks the asset dirty; a transient animation has none.
	if (UWidgetBlueprint* OwningBlueprint = Animation->GetTypedOuter<UWidgetBlueprint>())
	{
		OwningBlueprint->Modify();
	}
	MovieScene->Modify();
	UE::UMGEditor::Private::SetWidgetAnimationPlaybackLength(*MovieScene, LengthSeconds);
	return true;
}

bool UWidgetBlueprintEditorSubsystem::RemoveWidgetAnimation(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation)
{
	if (!UE::UMGEditor::Private::ValidateBlueprintAnimation(WidgetBlueprint, Animation, TEXT("RemoveWidgetAnimation")))
	{
		return false;
	}

	{
		const FScopedTransaction Transaction(LOCTEXT("DeleteAnimationTransaction", "Delete Animation"));
		WidgetBlueprint->Modify();
		const FName RemovedAnimationName = Animation->GetFName();
		// The transient package frees the name for a new animation at once; a redirector would keep reserving it.
		Animation->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors);
		WidgetBlueprint->Animations.Remove(Animation);
		WidgetBlueprint->OnVariableRemoved(RemovedAnimationName);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);

	if (FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint))
	{
		BlueprintEditor->NotifyWidgetAnimListChanged();
		if (BlueprintEditor->GetCurrentAnimation() == Animation)
		{
			BlueprintEditor->ChangeViewedAnimation(*UWidgetAnimation::GetNullAnimation());
		}
	}
	return true;
}

UWidgetAnimation* UWidgetBlueprintEditorSubsystem::CreateWidgetAnimationDuplicate(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation)
{
	UWidgetAnimation* NewAnimation = DuplicateObject<UWidgetAnimation>(
		Animation,
		WidgetBlueprint,
		MakeUniqueObjectName(WidgetBlueprint, UWidgetAnimation::StaticClass(), Animation->GetFName()));

	NewAnimation->MovieScene->Rename(*NewAnimation->GetName(), nullptr, REN_DontCreateRedirectors | REN_AllowPackageLinkerMismatch);
	NewAnimation->SetDisplayLabel(NewAnimation->GetName());
	return NewAnimation;
}

void UWidgetBlueprintEditorSubsystem::AddWidgetAnimation(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation)
{
	WidgetBlueprint->Modify();
	WidgetBlueprint->Animations.Add(Animation);
	WidgetBlueprint->OnVariableAdded(Animation->GetFName());

	if (FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint))
	{
		BlueprintEditor->NotifyWidgetAnimListChanged();
	}
}

UWidgetAnimation* UWidgetBlueprintEditorSubsystem::DuplicateWidgetAnimation(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation)
{
	if (!UE::UMGEditor::Private::ValidateBlueprintAnimation(WidgetBlueprint, Animation, TEXT("DuplicateWidgetAnimation")))
	{
		return nullptr;
	}

	UWidgetAnimation* NewAnimation = nullptr;
	{
		const FScopedTransaction Transaction(LOCTEXT("DuplicateAnimation", "Duplicate Animation"));
		NewAnimation = CreateWidgetAnimationDuplicate(WidgetBlueprint, Animation);
		AddWidgetAnimation(WidgetBlueprint, NewAnimation);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return NewAnimation;
}

bool UWidgetBlueprintEditorSubsystem::MoveWidgetAnimation(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, int32 NewIndex)
{
	if (!UE::UMGEditor::Private::ValidateBlueprintAnimation(WidgetBlueprint, Animation, TEXT("MoveWidgetAnimation")))
	{
		return false;
	}

	if (!WidgetBlueprint->Animations.IsValidIndex(NewIndex))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("MoveWidgetAnimation: NewIndex %d is out of range [0, %d]."), NewIndex, WidgetBlueprint->Animations.Num() - 1));
		return false;
	}

	if (WidgetBlueprint->Animations[NewIndex] == Animation)
	{
		return true;
	}

	{
		const FScopedTransaction Transaction(LOCTEXT("MoveAnimation", "Move Animation"));
		WidgetBlueprint->Modify();
		WidgetBlueprint->Animations.Remove(Animation);
		WidgetBlueprint->Animations.Insert(Animation, NewIndex);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);

	if (FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint))
	{
		BlueprintEditor->NotifyWidgetAnimListChanged();
	}
	return true;
}

FMovieSceneBindingProxy UWidgetBlueprintEditorSubsystem::AddWidgetToAnimation(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, UObject* ObjectToBind)
{
	if (!WidgetBlueprint || !Animation || !ObjectToBind)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("AddWidgetToAnimation: WidgetBlueprint, Animation and ObjectToBind are required."));
		return FMovieSceneBindingProxy();
	}

	UMovieScene* MovieScene = Animation->GetMovieScene();
	if (!MovieScene)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("AddWidgetToAnimation: Animation has no MovieScene."));
		return FMovieSceneBindingProxy();
	}

	FString BindingDisplayName;
	if (const UPanelSlot* Slot = Cast<UPanelSlot>(ObjectToBind))
	{
		if (!Slot->Content)
		{
			UKismetSystemLibrary::RaiseScriptError(TEXT("AddWidgetToAnimation: Cannot bind an empty UPanelSlot (Content is null)."));
			return FMovieSceneBindingProxy();
		}
		BindingDisplayName = Slot->Content->GetName();
	}
	else if (const UWidget* Widget = Cast<UWidget>(ObjectToBind))
	{
		BindingDisplayName = Widget->GetName();
	}
	else
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("AddWidgetToAnimation: ObjectToBind must be a UWidget or a UPanelSlot."));
		return FMovieSceneBindingProxy();
	}

	if (!UE::PropertyEditor::IsClassAllowed(ObjectToBind->GetClass()))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("AddWidgetToAnimation: '%s' is not permitted in this project."), *ObjectToBind->GetClass()->GetName()));
		return FMovieSceneBindingProxy();
	}

	// Bindings resolve by name against the user widget's own tree at runtime, so a widget of another blueprint never resolves.
	if (!ObjectToBind->IsIn(WidgetBlueprint))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("AddWidgetToAnimation: '%s' does not belong to '%s'; cross-blueprint bindings won't resolve at runtime. Bind a widget or slot from this Widget Blueprint instead."),
			*ObjectToBind->GetName(), *WidgetBlueprint->GetName()));
		return FMovieSceneBindingProxy();
	}

	if (!WidgetBlueprint->GeneratedClass || !WidgetBlueprint->GeneratedClass->IsChildOf(UUserWidget::StaticClass()))
	{
		FKismetEditorUtilities::CompileBlueprint(WidgetBlueprint);
	}
	if (!WidgetBlueprint->GeneratedClass || !WidgetBlueprint->GeneratedClass->IsChildOf(UUserWidget::StaticClass()))
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("AddWidgetToAnimation: Widget Blueprint has no valid UUserWidget GeneratedClass (compile failed?)."));
		return FMovieSceneBindingProxy();
	}

	const FScopedTransaction Transaction(LOCTEXT("AddWidgetToAnimation", "Add widget to animation"));
	WidgetBlueprint->Modify();
	Animation->Modify();
	MovieScene->Modify();

	const FGuid NewGuid = MovieScene->AddPossessable(BindingDisplayName, ObjectToBind->GetClass());
	if (!NewGuid.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("AddWidgetToAnimation: MovieScene::AddPossessable returned an invalid GUID."));
		return FMovieSceneBindingProxy();
	}

	// The context only tells a root widget binding apart and the binding entry is name based, so the CDO is enough.
	UUserWidget* BindingContext = WidgetBlueprint->GeneratedClass->GetDefaultObject<UUserWidget>();
	Animation->BindPossessableObject(NewGuid, *ObjectToBind, BindingContext);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
	return FMovieSceneBindingProxy(NewGuid, Animation);
}

TArray<FMovieSceneBindingProxy> UWidgetBlueprintEditorSubsystem::GetWidgetAnimationBindings(UWidgetAnimation* Animation)
{
	TArray<FMovieSceneBindingProxy> Result;
	if (!Animation)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetWidgetAnimationBindings: Animation is required."));
		return Result;
	}

	UMovieScene* MovieScene = Animation->GetMovieScene();
	if (!MovieScene)
	{
		return Result;
	}

	const int32 PossessableCount = MovieScene->GetPossessableCount();
	Result.Reserve(PossessableCount);
	for (int32 Index = 0; Index < PossessableCount; ++Index)
	{
		Result.Emplace(MovieScene->GetPossessable(Index).GetGuid(), Animation);
	}
	return Result;
}

bool UWidgetBlueprintEditorSubsystem::RemoveWidgetBinding(UWidgetAnimation* Animation, FGuid BindingGuid)
{
	if (!Animation)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("RemoveWidgetBinding: Animation is required."));
		return false;
	}

	if (!BindingGuid.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("RemoveWidgetBinding: BindingGuid is invalid."));
		return false;
	}

	UMovieScene* MovieScene = Animation->GetMovieScene();
	if (!MovieScene)
	{
		return false;
	}

	if (!MovieScene->FindPossessable(BindingGuid))
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("RemoveWidgetBinding: BindingGuid does not match an existing binding on this animation."));
		return false;
	}

	const FScopedTransaction Transaction(LOCTEXT("RemoveWidgetBinding", "Remove Widget Binding"));
	Animation->Modify();
	MovieScene->Modify();
	Animation->UnbindPossessableObjects(BindingGuid);
	MovieScene->RemovePossessable(BindingGuid);
	return true;
}

namespace UE::UMGEditor::Private
{
	/** The tree that animation bindings resolve against: the parent's tree for a child Widget Blueprint with no root widget. */
	const UWidgetTree* GetAnimatedWidgetTree(const UWidgetBlueprint& WidgetBlueprint)
	{
		const UWidgetTree* WidgetTree = WidgetBlueprint.WidgetTree;
		const UWidgetBlueprint* Ancestor = &WidgetBlueprint;
		while ((!WidgetTree || !WidgetTree->RootWidget) && Ancestor)
		{
			Ancestor = Cast<UWidgetBlueprint>(UBlueprint::GetBlueprintFromClass(Ancestor->ParentClass));
			if (Ancestor)
			{
				WidgetTree = Ancestor->WidgetTree;
			}
		}
		return WidgetTree;
	}

	/** The root binding animates the user widget itself, so it is always in the tree. */
	bool IsAnimationBindingWidgetInTree(const FWidgetAnimationBinding& Binding, const UWidgetTree* WidgetTree)
	{
		return Binding.bIsRootWidget || (WidgetTree && WidgetTree->FindWidget(Binding.WidgetName));
	}

	bool ValidateAnimationBindingEdit(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, const FGuid& BindingId,
		TConstArrayView<UWidget*> Widgets, FText& OutErrorMessage)
	{
		if (!WidgetBlueprint || !Animation)
		{
			OutErrorMessage = LOCTEXT("AnimationBinding_Required", "WidgetBlueprint and Animation are required.");
			return false;
		}

		if (!WidgetBlueprint->Animations.Contains(Animation))
		{
			OutErrorMessage = FText::Format(LOCTEXT("AnimationBinding_NotAnAnimation", "'{0}' is not an animation of '{1}'."),
				FText::FromString(Animation->GetName()), FText::FromString(WidgetBlueprint->GetName()));
			return false;
		}

		if (!Animation->GetMovieScene() || !Animation->GetMovieScene()->FindPossessable(BindingId))
		{
			OutErrorMessage = FText::Format(LOCTEXT("AnimationBinding_UnknownBinding", "{0} is not a binding of '{1}'."),
				FText::FromString(BindingId.ToString()), FText::FromString(Animation->GetName()));
			return false;
		}

		if (Widgets.IsEmpty())
		{
			OutErrorMessage = LOCTEXT("AnimationBinding_NoWidgets", "Widgets is empty.");
			return false;
		}

		if (!WidgetBlueprint->GeneratedClass || !WidgetBlueprint->GeneratedClass->IsChildOf(UUserWidget::StaticClass()))
		{
			OutErrorMessage = FText::Format(LOCTEXT("AnimationBinding_NoGeneratedClass", "'{0}' has no generated class. Compile it first."),
				FText::FromString(WidgetBlueprint->GetName()));
			return false;
		}

		for (int32 Index = 0; Index < Widgets.Num(); ++Index)
		{
			UWidget* Widget = Widgets[Index];
			if (!Widget || !WidgetBlueprint->WidgetTree || WidgetBlueprint->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
			{
				OutErrorMessage = FText::Format(LOCTEXT("AnimationBinding_ForeignWidget", "Widget '{0}' does not belong to WidgetBlueprint."),
					FText::FromString(Widget ? Widget->GetName() : TEXT("None")));
				return false;
			}

			// UWidgetAnimation::BindPossessableObject does not skip a widget that is already bound.
			if (Widgets.Left(Index).Contains(Widget))
			{
				OutErrorMessage = FText::Format(LOCTEXT("AnimationBinding_DuplicateWidget", "Widget '{0}' is listed more than once."), FText::FromString(Widget->GetName()));
				return false;
			}
		}
		return true;
	}

	/** An entry for the widget's slot animates the slot, so it does not count. */
	bool IsWidgetEntry(const FWidgetAnimationBinding& Entry, const UWidget& Widget)
	{
		return !Entry.bIsRootWidget && Entry.SlotWidgetName.IsNone() && Entry.WidgetName == Widget.GetFName();
	}

	/** The first binding other than ExcludedBindingId that animates Widget, or an invalid id. */
	FGuid FindAnimationBinding(const UWidgetAnimation& Animation, const UWidget& Widget, const FGuid& ExcludedBindingId = FGuid())
	{
		const FWidgetAnimationBinding* Entry = Animation.GetBindings().FindByPredicate([&Widget, &ExcludedBindingId](const FWidgetAnimationBinding& Candidate)
		{
			return Candidate.AnimationGuid != ExcludedBindingId && IsWidgetEntry(Candidate, Widget);
		});
		return Entry ? Entry->AnimationGuid : FGuid();
	}

	/** Only a Sequencer that shows Animation holds the animated state of the preview widgets. */
	FWidgetBlueprintEditor* FindEditorShowingAnimation(UWidgetBlueprint* WidgetBlueprint, const UWidgetAnimation* Animation)
	{
		FWidgetBlueprintEditor* BlueprintEditor = ::Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);
		return BlueprintEditor && BlueprintEditor->GetCurrentAnimation() == Animation && BlueprintEditor->GetSequencer() ? BlueprintEditor : nullptr;
	}
} // namespace UE::UMGEditor::Private

void UWidgetBlueprintEditorSubsystem::NotifyAnimationBindingsEdited(UWidgetBlueprint& WidgetBlueprint, FWidgetBlueprintEditor* BlueprintEditor)
{
	if (BlueprintEditor)
	{
		BlueprintEditor->SyncSequencersMovieSceneData();
	}
	else
	{
		FBlueprintEditorUtils::MarkBlueprintAsModified(&WidgetBlueprint);
	}
}

TArray<FWidgetAnimationBindingInfo> UWidgetBlueprintEditorSubsystem::GetWidgetAnimationBindingInfos(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation)
{
	TArray<FWidgetAnimationBindingInfo> Result;
	if (!WidgetBlueprint || !Animation)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetWidgetAnimationBindingInfos: WidgetBlueprint and Animation are required."));
		return Result;
	}

	UMovieScene* MovieScene = Animation->GetMovieScene();
	if (!MovieScene)
	{
		return Result;
	}

	const UWidgetTree* WidgetTree = UE::UMGEditor::Private::GetAnimatedWidgetTree(*WidgetBlueprint);
	for (int32 Index = 0; Index < MovieScene->GetPossessableCount(); ++Index)
	{
		const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(Index);
		FWidgetAnimationBindingInfo& Info = Result.Emplace_GetRef();
		Info.Binding = FMovieSceneBindingProxy(Possessable.GetGuid(), Animation);

		// One possessable can be bound to several widgets, so every entry for its GUID counts.
		for (const FWidgetAnimationBinding& Binding : Animation->GetBindings())
		{
			if (Binding.AnimationGuid != Possessable.GetGuid())
			{
				continue;
			}

			if (Info.WidgetNames.IsEmpty())
			{
				Info.SlotWidgetName = Binding.SlotWidgetName;
				Info.bIsRootWidget = Binding.bIsRootWidget;
			}

			Info.WidgetNames.Add(Binding.WidgetName);
			if (UE::UMGEditor::Private::IsAnimationBindingWidgetInTree(Binding, WidgetTree))
			{
				Info.bWidgetExists = true;
			}
		}
	}
	return Result;
}

void UWidgetBlueprintEditorSubsystem::UpdateAnimationBindingLabel(const UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, FGuid BindingId)
{
	if (!WidgetBlueprint || !Animation || !Animation->GetMovieScene())
	{
		return;
	}

	const UWidgetTree* WidgetTree = UE::UMGEditor::Private::GetAnimatedWidgetTree(*WidgetBlueprint);
	const FWidgetAnimationBinding* FirstBinding = nullptr;
	int32 ExistingWidgetCount = 0;
	for (const FWidgetAnimationBinding& Binding : Animation->GetBindings())
	{
		if (Binding.AnimationGuid != BindingId)
		{
			continue;
		}

		if (!FirstBinding)
		{
			FirstBinding = &Binding;
		}

		if (UE::UMGEditor::Private::IsAnimationBindingWidgetInTree(Binding, WidgetTree))
		{
			++ExistingWidgetCount;
		}
	}

	if (FirstBinding && ExistingWidgetCount > 0)
	{
		FString Label = FirstBinding->WidgetName.ToString();
		if (ExistingWidgetCount > 1)
		{
			Label.Appendf(TEXT(" (%d)"), ExistingWidgetCount);
		}
		Animation->GetMovieScene()->SetObjectDisplayName(BindingId, FText::FromString(Label));
	}
}

bool UWidgetBlueprintEditorSubsystem::AddWidgetsToAnimationBinding(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, FGuid BindingId, TConstArrayView<UWidget*> Widgets, FText& OutErrorMessage)
{
	if (!UE::UMGEditor::Private::ValidateAnimationBindingEdit(WidgetBlueprint, Animation, BindingId, Widgets, OutErrorMessage))
	{
		return false;
	}

	UMovieScene* MovieScene = Animation->GetMovieScene();
	for (UWidget* Widget : Widgets)
	{
		const FGuid ExistingBinding = UE::UMGEditor::Private::FindAnimationBinding(*Animation, *Widget);
		if (ExistingBinding.IsValid())
		{
			OutErrorMessage = FText::Format(LOCTEXT("AnimationBinding_AlreadyBound", "Widget '{0}' is already bound to '{1}'."),
				FText::FromString(Widget->GetName()), MovieScene->GetObjectDisplayName(ExistingBinding));
			return false;
		}
	}

	const FScopedTransaction Transaction(LOCTEXT("AddSelectedWidgetsToTrack", "Add Widgets to Track"));
	MovieScene->Modify();
	Animation->Modify();

	// The context only tells a root widget binding apart and the binding entry is name based, so the CDO is enough.
	UUserWidget* BindingContext = WidgetBlueprint->GeneratedClass->GetDefaultObject<UUserWidget>();
	for (UWidget* Widget : Widgets)
	{
		Animation->BindPossessableObject(BindingId, *Widget, BindingContext);
	}

	UpdateAnimationBindingLabel(WidgetBlueprint, Animation, BindingId);
	NotifyAnimationBindingsEdited(*WidgetBlueprint, UE::UMGEditor::Private::FindEditorShowingAnimation(WidgetBlueprint, Animation));
	return true;
}

bool UWidgetBlueprintEditorSubsystem::AddWidgetsToAnimationBinding(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, FGuid BindingId, const TArray<UWidget*>& Widgets)
{
	FText ErrorMessage;
	if (!AddWidgetsToAnimationBinding(WidgetBlueprint, Animation, BindingId, Widgets, ErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("AddWidgetsToAnimationBinding: %s"), *ErrorMessage.ToString()));
		return false;
	}
	return true;
}

bool UWidgetBlueprintEditorSubsystem::RemoveWidgetsFromAnimationBinding(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, FGuid BindingId, TConstArrayView<UWidget*> Widgets, FText& OutErrorMessage)
{
	if (!UE::UMGEditor::Private::ValidateAnimationBindingEdit(WidgetBlueprint, Animation, BindingId, Widgets, OutErrorMessage))
	{
		return false;
	}

	UMovieScene* MovieScene = Animation->GetMovieScene();
	TArray<FWidgetAnimationBinding> Entries;
	Entries.Reserve(Widgets.Num());
	for (UWidget* Widget : Widgets)
	{
		// A widget can have entries on several bindings; only the entry of BindingId goes.
		const FWidgetAnimationBinding* Entry = Animation->GetBindings().FindByPredicate([&BindingId, Widget](const FWidgetAnimationBinding& Candidate)
		{
			return Candidate.AnimationGuid == BindingId && UE::UMGEditor::Private::IsWidgetEntry(Candidate, *Widget);
		});
		if (!Entry)
		{
			OutErrorMessage = FText::Format(LOCTEXT("AnimationBinding_NotBound", "Widget '{0}' is not bound to '{1}'."),
				FText::FromString(Widget->GetName()), MovieScene->GetObjectDisplayName(BindingId));
			return false;
		}
		Entries.Add(*Entry);
	}

	const FScopedTransaction Transaction(LOCTEXT("RemoveWidgetsFromTrack", "Remove Widgets from Track"));
	MovieScene->Modify();
	Animation->Modify();

	FWidgetBlueprintEditor* BlueprintEditor = UE::UMGEditor::Private::FindEditorShowingAnimation(WidgetBlueprint, Animation);
	for (int32 Index = 0; Index < Widgets.Num(); ++Index)
	{
		Animation->RemoveBinding(Entries[Index]);
		if (UWidget* PreviewWidget = BlueprintEditor ? BlueprintEditor->GetReferenceFromTemplate(Widgets[Index]).GetPreview() : nullptr)
		{
			BlueprintEditor->GetSequencer()->PreAnimatedState.RestorePreAnimatedState(*PreviewWidget);
		}
	}

	UpdateAnimationBindingLabel(WidgetBlueprint, Animation, BindingId);
	NotifyAnimationBindingsEdited(*WidgetBlueprint, BlueprintEditor);
	return true;
}

bool UWidgetBlueprintEditorSubsystem::RemoveWidgetsFromAnimationBinding(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, FGuid BindingId, const TArray<UWidget*>& Widgets)
{
	FText ErrorMessage;
	if (!RemoveWidgetsFromAnimationBinding(WidgetBlueprint, Animation, BindingId, Widgets, ErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("RemoveWidgetsFromAnimationBinding: %s"), *ErrorMessage.ToString()));
		return false;
	}
	return true;
}

FGuid UWidgetBlueprintEditorSubsystem::ReplaceAnimationBindingWidgets(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, FGuid BindingId, TConstArrayView<UWidget*> Widgets, FText& OutErrorMessage)
{
	if (!UE::UMGEditor::Private::ValidateAnimationBindingEdit(WidgetBlueprint, Animation, BindingId, Widgets, OutErrorMessage))
	{
		return FGuid();
	}

	UMovieScene* MovieScene = Animation->GetMovieScene();
	for (UWidget* Widget : Widgets)
	{
		const FGuid ExistingBinding = UE::UMGEditor::Private::FindAnimationBinding(*Animation, *Widget, BindingId);
		if (ExistingBinding.IsValid())
		{
			OutErrorMessage = FText::Format(LOCTEXT("AnimationBinding_AlreadyBound", "Widget '{0}' is already bound to '{1}'."),
				FText::FromString(Widget->GetName()), MovieScene->GetObjectDisplayName(ExistingBinding));
			return FGuid();
		}
	}

	const FScopedTransaction Transaction(LOCTEXT("ReplaceTrackWithSelectedWidgets", "Replace Track with Selected Widgets"));
	Animation->Modify();
	MovieScene->Modify();

	FWidgetBlueprintEditor* BlueprintEditor = UE::UMGEditor::Private::FindEditorShowingAnimation(WidgetBlueprint, Animation);
	if (BlueprintEditor)
	{
		const TSharedPtr<ISequencer>& Sequencer = BlueprintEditor->GetSequencer();
		for (TWeakObjectPtr<> WeakObject : Sequencer->FindBoundObjects(BindingId, MovieSceneSequenceID::Root))
		{
			if (UObject* Object = WeakObject.Get())
			{
				Sequencer->PreAnimatedState.RestorePreAnimatedState(*Object);
			}
		}
	}
	Animation->UnbindPossessableObjects(BindingId);

	const FGuid NewBindingId = MovieScene->AddPossessable(Widgets[0]->GetName(), Widgets[0]->GetClass());
	MovieScene->MoveBindingContents(BindingId, NewBindingId);
	MovieScene->RemovePossessable(BindingId);

	UUserWidget* BindingContext = WidgetBlueprint->GeneratedClass->GetDefaultObject<UUserWidget>();
	for (UWidget* Widget : Widgets)
	{
		Animation->BindPossessableObject(NewBindingId, *Widget, BindingContext);
	}

	UpdateAnimationBindingLabel(WidgetBlueprint, Animation, NewBindingId);
	NotifyAnimationBindingsEdited(*WidgetBlueprint, BlueprintEditor);
	return NewBindingId;
}

FGuid UWidgetBlueprintEditorSubsystem::ReplaceAnimationBindingWidgets(UWidgetBlueprint* WidgetBlueprint, UWidgetAnimation* Animation, FGuid BindingId, const TArray<UWidget*>& Widgets)
{
	FText ErrorMessage;
	const FGuid NewBindingId = ReplaceAnimationBindingWidgets(WidgetBlueprint, Animation, BindingId, Widgets, ErrorMessage);
	if (!NewBindingId.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("ReplaceAnimationBindingWidgets: %s"), *ErrorMessage.ToString()));
	}
	return NewBindingId;
}

FWidgetAnimation2DTransformChannels UWidgetBlueprintEditorSubsystem::GetTransformMask2D(UMovieScene2DTransformSection* Section)
{
	FWidgetAnimation2DTransformChannels Result;
	if (!Section)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetTransformMask2D: Section is required."));
		return Result;
	}

	const EMovieScene2DTransformChannel Channels = Section->GetMask().GetChannels();
	Result.bTranslationX = EnumHasAllFlags(Channels, EMovieScene2DTransformChannel::TranslationX);
	Result.bTranslationY = EnumHasAllFlags(Channels, EMovieScene2DTransformChannel::TranslationY);
	Result.bRotation = EnumHasAllFlags(Channels, EMovieScene2DTransformChannel::Rotation);
	Result.bScaleX = EnumHasAllFlags(Channels, EMovieScene2DTransformChannel::ScaleX);
	Result.bScaleY = EnumHasAllFlags(Channels, EMovieScene2DTransformChannel::ScaleY);
	Result.bShearX = EnumHasAllFlags(Channels, EMovieScene2DTransformChannel::ShearX);
	Result.bShearY = EnumHasAllFlags(Channels, EMovieScene2DTransformChannel::ShearY);
	return Result;
}

bool UWidgetBlueprintEditorSubsystem::SetTransformMask2D(UMovieScene2DTransformSection* Section, const FWidgetAnimation2DTransformChannels& Channels)
{
	if (!Section)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetTransformMask2D: Section is required."));
		return false;
	}

	const TPair<bool, EMovieScene2DTransformChannel> ChannelStates[] =
	{
		{ Channels.bTranslationX, EMovieScene2DTransformChannel::TranslationX },
		{ Channels.bTranslationY, EMovieScene2DTransformChannel::TranslationY },
		{ Channels.bRotation, EMovieScene2DTransformChannel::Rotation },
		{ Channels.bScaleX, EMovieScene2DTransformChannel::ScaleX },
		{ Channels.bScaleY, EMovieScene2DTransformChannel::ScaleY },
		{ Channels.bShearX, EMovieScene2DTransformChannel::ShearX },
		{ Channels.bShearY, EMovieScene2DTransformChannel::ShearY },
	};

	EMovieScene2DTransformChannel Mask = EMovieScene2DTransformChannel::None;
	for (const TPair<bool, EMovieScene2DTransformChannel>& ChannelState : ChannelStates)
	{
		if (ChannelState.Key)
		{
			Mask |= ChannelState.Value;
		}
	}

	const FScopedTransaction Transaction(LOCTEXT("SetTransformMask2D", "Set 2D Transform Active Channels"));
	Section->Modify();
	// SetMask also drops the channel proxy, so the section's channel list rebuilds with the new mask.
	Section->SetMask(FMovieScene2DTransformMask(Mask));
	return true;
}

bool UWidgetBlueprintEditorSubsystem::SetWidgetMaterialTrackBrushPropertyPath(UMovieSceneWidgetMaterialTrack* Track, const TArray<FName>& BrushPropertyPath)
{
	if (!Track)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetWidgetMaterialTrackBrushPropertyPath: Track is required."));
		return false;
	}

	if (BrushPropertyPath.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetWidgetMaterialTrackBrushPropertyPath: BrushPropertyPath is required."));
		return false;
	}

	const FScopedTransaction Transaction(LOCTEXT("SetWidgetMaterialTrackBrushPropertyPath", "Set Widget Material Track Brush Property Path"));
	Track->Modify();
	Track->SetBrushPropertyNamePath(BrushPropertyPath);
	return true;
}

TArray<FName> UWidgetBlueprintEditorSubsystem::GetWidgetMaterialTrackBrushPropertyPath(UMovieSceneWidgetMaterialTrack* Track)
{
	if (!Track)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("GetWidgetMaterialTrackBrushPropertyPath: Track is required."));
		return TArray<FName>();
	}
	return Track->GetBrushPropertyNamePath();
}

// ============================================================================
// UI Components
// ============================================================================

FUMGWidgetInfo UWidgetBlueprintEditorSubsystem::AddUIComponent(UWidgetBlueprint* WidgetBlueprint, FName WidgetName, TSubclassOf<UUIComponent> ComponentClass)
{
	FUMGWidgetInfo EmptyInfo;

	if (!WidgetBlueprint || WidgetName.IsNone() || !ComponentClass)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("AddUIComponent: WidgetBlueprint, WidgetName, and ComponentClass are required."));
		return EmptyInfo;
	}

	if (!UE::PropertyEditor::IsClassAllowed(ComponentClass))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("AddUIComponent: ComponentClass '%s' is not permitted in this project."), *ComponentClass->GetName()));
		return EmptyInfo;
	}

	FText OutErrorMessage;
	UWidget* Widget = UWidgetBlueprintEditorSubsystem::AddUIComponent(WidgetBlueprint, ComponentClass.Get(), WidgetName, OutErrorMessage);
	if (!Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("AddUIComponent: %s"), *OutErrorMessage.ToString()));
		return EmptyInfo;
	}

	FUMGWidgetInfo Info = UWidgetBlueprintEditorSubsystem::GetWidgetInfo(Widget, Widget->GetParent());
	if (UUIComponentWidgetBlueprintExtension* Ext = UWidgetBlueprintExtension::GetExtension<UUIComponentWidgetBlueprintExtension>(WidgetBlueprint))
	{
		for (UUIComponent* Component : Ext->GetComponentsFor(Widget))
		{
			if (Component)
			{
				FUMGUIComponentInfo CompInfo;
				CompInfo.Component = Component;
				CompInfo.ComponentClassPath = UE::UMGEditor::Private::GetResolvableClassPath(Component->GetClass());
				Info.UIComponents.Add(MoveTemp(CompInfo));
			}
		}
	}
	return Info;
}

bool UWidgetBlueprintEditorSubsystem::RemoveUIComponent(UWidgetBlueprint* WidgetBlueprint, FName WidgetName, TSubclassOf<UUIComponent> ComponentClass)
{
	if (!WidgetBlueprint || WidgetName.IsNone() || !ComponentClass)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("RemoveUIComponent: WidgetBlueprint, WidgetName, and ComponentClass are required."));
		return false;
	}

	FText OutErrorMessage;
	if (!UWidgetBlueprintEditorSubsystem::RemoveUIComponent(WidgetBlueprint, ComponentClass.Get(), WidgetName, OutErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("RemoveUIComponent: %s"), *OutErrorMessage.ToString()));
		return false;
	}
	return true;
}

bool UWidgetBlueprintEditorSubsystem::MoveUIComponent(UWidgetBlueprint* WidgetBlueprint, FName WidgetName, TSubclassOf<UUIComponent> ComponentClassToMove, TSubclassOf<UUIComponent> RelativeToComponentClass, bool bMoveAfter)
{
	if (!WidgetBlueprint || WidgetName.IsNone() || !ComponentClassToMove || !RelativeToComponentClass)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("MoveUIComponent: WidgetBlueprint, WidgetName, ComponentClassToMove, and RelativeToComponentClass are required."));
		return false;
	}

	FText OutErrorMessage;
	if (!UWidgetBlueprintEditorSubsystem::MoveUIComponent(WidgetBlueprint, ComponentClassToMove.Get(), RelativeToComponentClass.Get(), WidgetName, bMoveAfter, OutErrorMessage))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("MoveUIComponent: %s"), *OutErrorMessage.ToString()));
		return false;
	}
	return true;
}

// ============================================================================
// Canvas Slot
// ============================================================================

bool UWidgetBlueprintEditorSubsystem::IsCanvasSlotPainted(UCanvasPanelSlot& Slot)
{
	const UCanvasPanel* Canvas = Cast<UCanvasPanel>(Slot.Parent);
	if (!Canvas)
	{
		return false;
	}
	const TSharedPtr<SConstraintCanvas> CanvasWidget = Canvas->GetCanvasWidget();
	FGeometry SlotGeometry;
	return CanvasWidget && !CanvasWidget->GetCachedGeometry().GetLocalSize().IsNearlyZero() && Canvas->GetGeometryForSlot(&Slot, SlotGeometry);
}

FAnchorData UWidgetBlueprintEditorSubsystem::RebaseCanvasSlotLayout(UCanvasPanelSlot& Slot, const FAnchorData& OldLayout,
	const FAnchorData& NewLayout)
{
	const FAnchorData SlotLayout = Slot.GetLayout();
	Slot.SetLayout(OldLayout);
	Slot.SaveBaseLayout();
	Slot.SetLayout(NewLayout);
	Slot.RebaseLayout();
	const FAnchorData RebasedLayout = Slot.GetLayout();
	Slot.SetLayout(SlotLayout);
	return RebasedLayout;
}

FAnchorData UWidgetBlueprintEditorSubsystem::ApplyAnchorPresetOptions(const FAnchorData& Layout, bool bResetPosition, bool bMatchAlignment)
{
	FAnchorData Result = Layout;
	if (bResetPosition)
	{
		Result.Offsets = FMargin(0.0f, 0.0f,
			Layout.Anchors.IsStretchedHorizontal() ? 0.0f : Layout.Offsets.Right,
			Layout.Anchors.IsStretchedVertical() ? 0.0f : Layout.Offsets.Bottom);
	}

	if (bMatchAlignment)
	{
		Result.Alignment = FVector2D(
			Layout.Anchors.IsStretchedHorizontal() ? 0.0 : Layout.Anchors.Minimum.X,
			Layout.Anchors.IsStretchedVertical() ? 0.0 : Layout.Anchors.Minimum.Y);
	}
	return Result;
}

FAnchorData UWidgetBlueprintEditorSubsystem::SetCanvasSlotAnchors(UWidgetBlueprint* WidgetBlueprint, UWidget* Widget, const FAnchors& Anchors,
	bool bPreservePosition, bool bResetPosition, bool bMatchAlignment)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetCanvasSlotAnchors: WidgetBlueprint is required."));
		return FAnchorData();
	}

	if (!Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetCanvasSlotAnchors: Widget is required."));
		return FAnchorData();
	}

	switch (AssetScriptingUtils::GetAssetAccess(*WidgetBlueprint, /*bRequireWritable=*/true))
	{
	case AssetScriptingUtils::EAssetAccess::Allowed:
		break;
	case AssetScriptingUtils::EAssetAccess::PathNotAllowed:
	case AssetScriptingUtils::EAssetAccess::NotVisible:
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetCanvasSlotAnchors: No widget blueprint '%s'."), *AssetScriptingUtils::ConvertToVirtualPath(*WidgetBlueprint)));
		return FAnchorData();
	case AssetScriptingUtils::EAssetAccess::ReadOnly:
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetCanvasSlotAnchors: '%s' is read-only in this editor."), *WidgetBlueprint->GetName()));
		return FAnchorData();
	}

	if (!WidgetBlueprint->WidgetTree || WidgetBlueprint->WidgetTree->FindWidget(Widget->GetFName()) != Widget)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetCanvasSlotAnchors: '%s' is not in the widget tree of '%s'."), *Widget->GetName(), *WidgetBlueprint->GetName()));
		return FAnchorData();
	}

	UCanvasPanelSlot* TemplateSlot = Cast<UCanvasPanelSlot>(Widget->Slot);
	if (!TemplateSlot)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetCanvasSlotAnchors: '%s' is not in a Canvas Panel, so it has no anchors. Its slot is %s."),
			*Widget->GetName(), Widget->Slot ? *Widget->Slot->GetClass()->GetName() : TEXT("none")));
		return FAnchorData();
	}

	const auto IsAnchorValue = [](double Value)
	{
		return FMath::IsWithinInclusive(Value, 0.0, 1.0);
	};
	if (!IsAnchorValue(Anchors.Minimum.X) || !IsAnchorValue(Anchors.Minimum.Y)
		|| !IsAnchorValue(Anchors.Maximum.X) || !IsAnchorValue(Anchors.Maximum.Y)
		|| Anchors.Minimum.X > Anchors.Maximum.X || Anchors.Minimum.Y > Anchors.Maximum.Y)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("SetCanvasSlotAnchors: Anchors must be between 0 and 1 with Minimum not greater than Maximum, ")
			TEXT("got Minimum (%g, %g) and Maximum (%g, %g)."),
			Anchors.Minimum.X, Anchors.Minimum.Y, Anchors.Maximum.X, Anchors.Maximum.Y));
		return FAnchorData();
	}

	FWidgetBlueprintEditor* BlueprintEditor = Private::GetWidgetBlueprintEditorIfOpen(WidgetBlueprint);
	const UWidget* PreviewWidget = Private::GetPreviewWidgetFromTemplate(BlueprintEditor, Widget);
	UCanvasPanelSlot* PreviewSlot = PreviewWidget ? Cast<UCanvasPanelSlot>(PreviewWidget->Slot) : nullptr;

	const FAnchorData OldLayout = TemplateSlot->GetLayout();
	FAnchorData NewLayout = OldLayout;
	NewLayout.Anchors = Anchors;
	if (bPreservePosition)
	{
		// A preview that was never painted falls back to a drawn instance, which has the same size.
		TOptional<FAnchorData> RebasedLayout;
		if (PreviewSlot && IsCanvasSlotPainted(*PreviewSlot))
		{
			RebasedLayout = RebaseCanvasSlotLayout(*PreviewSlot, OldLayout, NewLayout);
		}
		else
		{
			if (!WidgetBlueprint->GeneratedClass)
			{
				UKismetSystemLibrary::RaiseScriptError(FString::Printf(
					TEXT("SetCanvasSlotAnchors: '%s' has no generated class. Compile it first."), *WidgetBlueprint->GetName()));
				return FAnchorData();
			}

			if (!FSlateApplication::IsInitialized() || !FApp::CanEverRender())
			{
				UKismetSystemLibrary::RaiseScriptError(
					TEXT("SetCanvasSlotAnchors: Keeping the position lays the widget out, which is unavailable in a commandlet or with -nullrhi. ")
					TEXT("Pass bPreservePosition false."));
				return FAnchorData();
			}

			UUserWidget* LayoutInstance = Private::CreateUserWidgetForImage(WidgetBlueprint);
			ON_SCOPE_EXIT
			{
				FWidgetBlueprintEditorUtils::DestroyUserWidget(LayoutInstance);
			};
			// Keeps the instance's Slate widgets, and their painted geometry, alive after the draw's window releases them.
			const TSharedRef<SWidget> LayoutInstanceContent = LayoutInstance->TakeWidget();
			UTextureRenderTarget2D* RenderTarget2D = NewObject<UTextureRenderTarget2D>();
			const UWidget* InstanceWidget = FWidgetBlueprintEditorUtils::DrawSWidgetInRenderTarget(LayoutInstance, RenderTarget2D).IsSet()
				? LayoutInstance->GetWidgetFromName(Widget->GetFName())
				: nullptr;
			UCanvasPanelSlot* InstanceSlot = InstanceWidget ? Cast<UCanvasPanelSlot>(InstanceWidget->Slot) : nullptr;
			if (InstanceSlot && IsCanvasSlotPainted(*InstanceSlot))
			{
				RebasedLayout = RebaseCanvasSlotLayout(*InstanceSlot, OldLayout, NewLayout);
			}
		}

		if (!RebasedLayout.IsSet())
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("SetCanvasSlotAnchors: The Canvas Panel of '%s' could not be laid out at the designer's preview size, ")
				TEXT("so its position cannot be kept. Check that the panel is not hidden in the designer, open the blueprint in the widget editor, ")
				TEXT("or pass bPreservePosition false."),
				*Widget->GetName()));
			return FAnchorData();
		}
		NewLayout = RebasedLayout.GetValue();
	}
	NewLayout = ApplyAnchorPresetOptions(NewLayout, bResetPosition, bMatchAlignment);

	const FScopedTransaction Transaction(LOCTEXT("ChangeAnchors", "Changed Anchors"));

	// Modify records only transactional objects; the Details panel's migration sets the flag too.
	TemplateSlot->SetFlags(RF_Transactional);
	TemplateSlot->Modify();
	// SetLayout broadcasts no property change, which an auto-keying or auto-tracking Sequencer would record; undo rebuilds the preview.
	TemplateSlot->SetLayout(NewLayout);
	if (PreviewSlot)
	{
		PreviewSlot->SetLayout(NewLayout);
	}
	FBlueprintEditorUtils::MarkBlueprintAsModified(WidgetBlueprint);
	return NewLayout;
}

// ============================================================================
// Palette
// ============================================================================

namespace UE::UMGEditor::Private
{
	UUserWidget* GetPaletteDefaultWidget(UWidgetBlueprint* WidgetBlueprint, const TCHAR* FunctionName)
	{
		if (!WidgetBlueprint)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: WidgetBlueprint is required."), FunctionName));
			return nullptr;
		}

		UUserWidget* DefaultWidget = WidgetBlueprint->GeneratedClass ? WidgetBlueprint->GeneratedClass->GetDefaultObject<UUserWidget>() : nullptr;
		if (!DefaultWidget)
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s: '%s' has no generated class. Compile it first."), FunctionName, *WidgetBlueprint->GetName()));
		}
		return DefaultWidget;
	}
} // namespace UE::UMGEditor::Private

FText UWidgetBlueprintEditorSubsystem::GetPaletteCategory(UWidgetBlueprint* WidgetBlueprint)
{
	const UUserWidget* DefaultWidget = UE::UMGEditor::Private::GetPaletteDefaultWidget(WidgetBlueprint, TEXT("GetPaletteCategory"));
	return DefaultWidget ? DefaultWidget->PaletteCategory : FText::GetEmpty();
}

void UWidgetBlueprintEditorSubsystem::SetPaletteCategory(UWidgetBlueprint* WidgetBlueprint, const FText& Category)
{
	UUserWidget* DefaultWidget = UE::UMGEditor::Private::GetPaletteDefaultWidget(WidgetBlueprint, TEXT("SetPaletteCategory"));
	if (!DefaultWidget)
	{
		return;
	}

	if (Category.IsEmptyOrWhitespace())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("SetPaletteCategory: Category cannot be empty."));
		return;
	}

	DefaultWidget->PaletteCategory = Category;
	// The palette reads this asset registry tag for blueprints that are not loaded.
	WidgetBlueprint->PaletteCategory = Category.ToString();

	// A structural change makes open palettes rebuild under the new category.
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(WidgetBlueprint);
}

// ============================================================================
// Lifecycle
// ============================================================================

bool UWidgetBlueprintEditorSubsystem::CompileWidgetBlueprint(UWidgetBlueprint* WidgetBlueprint)
{
	if (!WidgetBlueprint)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CompileWidgetBlueprint: WidgetBlueprint is required."));
		return false;
	}

	// A compile would replace the bytecode that the paused script frame still runs.
	if (FSlateApplication::IsInitialized() && FSlateApplication::Get().InKismetDebuggingMode())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CompileWidgetBlueprint: Not supported while Blueprint execution is paused at a breakpoint."));
		return false;
	}

	if (GEditor->IsPlayingSessionInEditor() && !UUserWidget::IsLiveEditInPIEEnabled())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CompileWidgetBlueprint: Not supported during PIE unless UMG.Editor.LiveEditInPIE is on."));
		return false;
	}

	// The compiler downgrades missing BindWidgets to warnings while bIsNewlyCreated is set, which hides real errors.
	WidgetBlueprint->bIsNewlyCreated = false;

	FKismetEditorUtilities::CompileBlueprint(WidgetBlueprint, EBlueprintCompileOptions::SkipSave);

	if (WidgetBlueprint->Status != BS_Error)
	{
		return true;
	}

	// Collect error messages from graph nodes.
	FString Errors;
	TArray<UEdGraph*> AllGraphs;
	AllGraphs.Append(WidgetBlueprint->UbergraphPages);
	AllGraphs.Append(WidgetBlueprint->FunctionGraphs);
	for (UEdGraph* Graph : AllGraphs)
	{
		if (!Graph) continue;
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			if (Node && Node->bHasCompilerMessage && Node->ErrorType <= (int32)EMessageSeverity::Error)
			{
				if (!Errors.IsEmpty()) Errors += TEXT("; ");
				Errors += Node->ErrorMsg;
			}
		}
	}

	// BindWidget errors come through the compiler message log, not graph nodes.
	if (Errors.IsEmpty())
	{
		TSharedRef<IMessageLogListing> LogListing = FCompilerResultsLog::GetBlueprintMessageLog(WidgetBlueprint);
		const TArray<TSharedRef<FTokenizedMessage>>& Messages = LogListing->GetFilteredMessages();
		for (const TSharedRef<FTokenizedMessage>& Msg : Messages)
		{
			if (Msg->GetSeverity() <= EMessageSeverity::Error)
			{
				if (!Errors.IsEmpty()) Errors += TEXT("; ");
				Errors += Msg->ToText().ToString();
			}
		}
	}

	if (Errors.IsEmpty())
	{
		Errors = TEXT("Blueprint has compile errors.");
	}

	UKismetSystemLibrary::RaiseScriptError(FString::Printf(
		TEXT("CompileWidgetBlueprint: Compilation failed. %s"), *Errors));
	return false;
}

#undef LOCTEXT_NAMESPACE