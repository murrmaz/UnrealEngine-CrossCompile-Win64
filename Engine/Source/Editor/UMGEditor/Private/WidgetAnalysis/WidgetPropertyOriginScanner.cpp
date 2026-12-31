// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "WidgetPropertyOriginScanner.h"
#include "WidgetBlueprintAnalysisExtensions.h"
#include "WidgetBlueprintEditorSubsystem.h"
#include "WidgetPropertyReflectionUtils.h"
#include "WidgetPropertyTracer.h"
#include "WidgetBlueprintAnalysisTypes.h"
#include "WidgetBlueprint.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetTree.h"
#include "Blueprint/UserWidgetVariantResolver.h"
#include "Components/Widget.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Templates/ValueOrError.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollection.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace
{
	// Nearest native ancestor, skipping Blueprint-generated classes.
	const UClass* FindNearestNativeClass(const UClass* Class)
	{
		while (Class && Class->ClassGeneratedBy)
		{
			Class = Class->GetSuperClass();
		}
		return Class;
	}

	// True for the direct content root of a named slot, not a descendant inside it.
	bool IsDirectNamedSlotContent(const UWidgetTree* WidgetTree, const UWidget* Widget)
	{
		for (const TPair<FName, TObjectPtr<UWidget>>& SlotEntry : WidgetTree->NamedSlotBindings)
		{
			if (SlotEntry.Value == Widget)
			{
				return true;
			}
		}
		return false;
	}

	bool PassesPropertyNameFilter(FName PropertyName, const FString& PropertyNameFilter)
	{
		return PropertyNameFilter.IsEmpty() || PropertyNameFilter == PropertyName.ToString();
	}

	bool PassesWidgetNameFilter(FName WidgetName, const FString& WidgetNameFilter)
	{
		return WidgetNameFilter.IsEmpty() || WidgetNameFilter == WidgetName.ToString();
	}

	void AddClassDefaultAndArchetypeOrigins(UWidget* Widget, const FProperty* Property, bool bIsNamedSlotContent,
		bool bIncludeArchetypeEntry, TArray<FWidgetPropertyOverrideEntry>& OutOrigins)
	{
		const UClass* WidgetClass = Widget->GetClass();
		const UClass* NativeClass = FindNearestNativeClass(WidgetClass);
		if (!NativeClass)
		{
			return;
		}

		// Blueprint-added properties may not exist on the native CDO.
		const UClass* PropertyOwnerClass = Property->GetOwnerClass();
		const bool bPropertyIsNative = PropertyOwnerClass && NativeClass->IsChildOf(PropertyOwnerClass);

		FString NativeValue;
		if (bPropertyIsNative)
		{
			NativeValue = FWidgetPropertyReflectionUtils::ExportPropertyValue(Property, NativeClass->GetDefaultObject());

			FWidgetPropertyOverrideEntry& NativeOrigin = OutOrigins.AddDefaulted_GetRef();
			NativeOrigin.WidgetName = Widget->GetFName();
			NativeOrigin.PropertyName = Property->GetName();
			NativeOrigin.Source = EWidgetPropertyAssignmentSource::NativeClassDefault;
			NativeOrigin.ApplicationStatus = EWidgetPropertyApplicationStatus::Applied;
			NativeOrigin.SourceDetail = FString::Printf(TEXT("Widget=%s; native class %s default"), *Widget->GetName(), *NativeClass->GetName());
			NativeOrigin.ExportedValue = NativeValue;
		}

		if (WidgetClass != NativeClass)
		{
			const FString GeneratedValue = FWidgetPropertyReflectionUtils::ExportPropertyValue(Property, WidgetClass->GetDefaultObject());
			if (!bPropertyIsNative || GeneratedValue != NativeValue)
			{
				FWidgetPropertyOverrideEntry& GeneratedOrigin = OutOrigins.AddDefaulted_GetRef();
				GeneratedOrigin.WidgetName = Widget->GetFName();
				GeneratedOrigin.PropertyName = Property->GetName();
				GeneratedOrigin.Source = EWidgetPropertyAssignmentSource::GeneratedClassDefault;
				GeneratedOrigin.ApplicationStatus = EWidgetPropertyApplicationStatus::Applied;
				GeneratedOrigin.SourceDetail = FString::Printf(TEXT("Widget=%s; generated class %s default"), *Widget->GetName(), *WidgetClass->GetName());
				GeneratedOrigin.ExportedValue = GeneratedValue;
			}
		}

		if (bIncludeArchetypeEntry)
		{
			FWidgetPropertyOverrideEntry& ArchetypeOrigin = OutOrigins.AddDefaulted_GetRef();
			ArchetypeOrigin.WidgetName = Widget->GetFName();
			ArchetypeOrigin.PropertyName = Property->GetName();
			ArchetypeOrigin.Source = bIsNamedSlotContent ? EWidgetPropertyAssignmentSource::NamedSlotArchetype : EWidgetPropertyAssignmentSource::WidgetTreeArchetype;
			ArchetypeOrigin.ApplicationStatus = EWidgetPropertyApplicationStatus::Applied;
			ArchetypeOrigin.SourceDetail = FString::Printf(TEXT("Widget=%s; %s"), *Widget->GetName(),
				bIsNamedSlotContent ? TEXT("named-slot content archetype") : TEXT("widget-tree archetype"));
			ArchetypeOrigin.ExportedValue = FWidgetPropertyReflectionUtils::ExportPropertyValue(Property, Widget);
		}
	}

	// Finds an already loaded variant class while object finds are unsafe; loading one then is fatal. Returns the retryable error otherwise.
	TValueOrError<const UClass*, FString> FindLoadedVariantClass(const FSoftClassPath& VariantClassPath)
	{
		if (IsGarbageCollectingAndLockingUObjectHashTables())
		{
			return MakeError(FString::Printf(TEXT("%s cannot be resolved while garbage collection is running; retry when it finishes"), *VariantClassPath.ToString()));
		}

		UObject* Object = nullptr;
		{
			UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
			Object = VariantClassPath.ResolveObject();
		}
		if (!Object)
		{
			return MakeError(FString::Printf(TEXT("%s is not loaded and cannot be loaded while a package is saving; retry when the save finishes"), *VariantClassPath.ToString()));
		}
		// PreSave may have changed objects in the saving package.
		if (UE::IsSavingPackage(Object))
		{
			return MakeError(FString::Printf(TEXT("%s is in a package that is saving; retry when the save finishes"), *VariantClassPath.ToString()));
		}
		return MakeValue(Cast<UClass>(Object));
	}

	// Variant classes are cached per widget class.
	const TArray<const UClass*>& ResolveVariantClasses(const UClass* WidgetClass, TMap<const UClass*, TArray<const UClass*>>& VariantClassCache)
	{
		if (const TArray<const UClass*>* Cached = VariantClassCache.Find(WidgetClass))
		{
			return *Cached;
		}

		TArray<const UClass*>& Resolved = VariantClassCache.Add(WidgetClass);
		if (!WidgetClass->ImplementsInterface(UUserWidgetVariantResolver::StaticClass()))
		{
			return Resolved;
		}

		const UStruct* MetaOwner = WidgetClass->HasMetaDataHierarchical(UMG_VARIANT_CLASSES_META);
		if (!MetaOwner)
		{
			return Resolved;
		}

		const FString VariantClassesMeta = MetaOwner->GetMetaData(UMG_VARIANT_CLASSES_META);
		TArray<FString> VariantClassPaths;
		VariantClassesMeta.ParseIntoArray(VariantClassPaths, TEXT(","), /*bCullEmpty=*/true);

		for (FString& VariantClassPath : VariantClassPaths)
		{
			VariantClassPath.TrimStartAndEndInline();
			if (!UE::IsFindObjectAllowed())
			{
				TValueOrError<const UClass*, FString> Found = FindLoadedVariantClass(FSoftClassPath(VariantClassPath));
				if (Found.HasError())
				{
					UKismetSystemLibrary::RaiseScriptError(TEXT("TraceWidgetPropertyOverrides: Variant class ") + Found.GetError());
					continue;
				}
				const UClass* VariantClass = Found.GetValue();
				if (VariantClass && VariantClass->IsChildOf<UUserWidget>())
				{
					Resolved.Add(VariantClass);
				}
			}
			else if (const UClass* VariantClass = FSoftClassPath(VariantClassPath).TryLoadClass<UUserWidget>())
			{
				Resolved.Add(VariantClass);
			}
			// When finds are allowed, a variant class in an unmounted plugin may fail to load and is skipped.
		}

		return Resolved;
	}

	// Variants whose CDO value differs; which one is used is a runtime choice.
	void AddVariantResolverOrigins(const UWidget* Widget, const FProperty* Property,
		TMap<const UClass*, TArray<const UClass*>>& VariantClassCache, TArray<FWidgetPropertyOverrideEntry>& OutOrigins)
	{
		const UClass* WidgetClass = Widget->GetClass();
		const TArray<const UClass*>& VariantClasses = ResolveVariantClasses(WidgetClass, VariantClassCache);
		if (VariantClasses.IsEmpty())
		{
			return;
		}

		const FString BaseValue = FWidgetPropertyReflectionUtils::ExportPropertyValue(Property, WidgetClass->GetDefaultObject());

		for (const UClass* VariantClass : VariantClasses)
		{
			const FProperty* VariantProperty = VariantClass->FindPropertyByName(Property->GetFName());
			if (!VariantProperty)
			{
				continue;
			}

			const FString VariantValue = FWidgetPropertyReflectionUtils::ExportPropertyValue(VariantProperty, VariantClass->GetDefaultObject());
			if (VariantValue == BaseValue)
			{
				continue;
			}

			FWidgetPropertyOverrideEntry& VariantOrigin = OutOrigins.AddDefaulted_GetRef();
			VariantOrigin.WidgetName = Widget->GetFName();
			VariantOrigin.PropertyName = Property->GetName();
			VariantOrigin.Source = EWidgetPropertyAssignmentSource::VariantResolver;
			VariantOrigin.ApplicationStatus = EWidgetPropertyApplicationStatus::DeclaredButUnconfirmed;
			VariantOrigin.SourceDetail = FString::Printf(TEXT("Widget=%s; variant class %s (via %s's IUserWidgetVariantResolver)"),
				*Widget->GetName(), *VariantClass->GetName(), *WidgetClass->GetName());
			VariantOrigin.ExportedValue = VariantValue;
		}
	}

	// Skips pairs covered by graph writes, filtered out, or unchanged from the default.
	void ScanWidgetPropertyOrigins(UWidget* Widget, const FProperty* Property, bool bIsNamedSlotContent,
		const TSet<TPair<FName, FName>>& GraphCoveredWidgetProperties, const FString& PropertyNameFilter,
		TMap<const UClass*, TArray<const UClass*>>& VariantClassCache, TArray<FWidgetPropertyOverrideEntry>& OutOrigins)
	{
		if (!FWidgetPropertyReflectionUtils::ShouldEmitProperty(Property, Widget, TEXT(""), /*bSkipDefaultValues=*/false))
		{
			return;
		}

		if (!PassesPropertyNameFilter(Property->GetFName(), PropertyNameFilter))
		{
			return;
		}

		const TPair<FName, FName> WidgetPropertyKey(Widget->GetFName(), Property->GetFName());
		if (GraphCoveredWidgetProperties.Contains(WidgetPropertyKey))
		{
			return;
		}

		const bool bArchetypeOverridden = !FWidgetPropertyReflectionUtils::MatchesArchetype(Property, Widget);
		const bool bExplicitlyFiltered = !PropertyNameFilter.IsEmpty();
		if (!bArchetypeOverridden && !bExplicitlyFiltered)
		{
			return;
		}

		AddClassDefaultAndArchetypeOrigins(Widget, Property, bIsNamedSlotContent, bArchetypeOverridden, OutOrigins);

		if (bArchetypeOverridden || bExplicitlyFiltered)
		{
			AddVariantResolverOrigins(Widget, Property, VariantClassCache, OutOrigins);
		}
	}

	// Widgets the name filter excludes are skipped before their variant classes are resolved, which can raise a script error.
	void ScanClassDefaultArchetypeAndVariantOrigins(const UWidgetBlueprint* WidgetBlueprint,
		const TSet<TPair<FName, FName>>& GraphCoveredWidgetProperties, const FString& PropertyNameFilter,
		const FString& WidgetNameFilter, TArray<FWidgetPropertyOverrideEntry>& OutOrigins)
	{
		const UWidgetTree* WidgetTree = WidgetBlueprint->WidgetTree;
		TArray<UWidget*> AllWidgets;
		WidgetTree->GetAllWidgets(AllWidgets);

		TMap<const UClass*, TArray<const UClass*>> VariantClassCache;

		for (UWidget* Widget : AllWidgets)
		{
			if (!Widget || !PassesWidgetNameFilter(Widget->GetFName(), WidgetNameFilter))
			{
				continue;
			}

			const bool bIsNamedSlotContent = IsDirectNamedSlotContent(WidgetTree, Widget);

			for (TFieldIterator<FProperty> PropertyIt(Widget->GetClass()); PropertyIt; ++PropertyIt)
			{
				ScanWidgetPropertyOrigins(Widget, *PropertyIt, bIsNamedSlotContent, GraphCoveredWidgetProperties,
					PropertyNameFilter, VariantClassCache, OutOrigins);
			}
		}
	}

	void ScanLegacyBindingOrigins(const UWidgetBlueprint* WidgetBlueprint, const TSet<TPair<FName, FName>>& GraphCoveredWidgetProperties,
		const FString& PropertyNameFilter, TArray<FWidgetPropertyOverrideEntry>& OutOrigins)
	{
		for (const FDelegateEditorBinding& Binding : WidgetBlueprint->Bindings)
		{
			const FName WidgetName(*Binding.ObjectName);
			const FName PropertyName = Binding.PropertyName;

			if (!PassesPropertyNameFilter(PropertyName, PropertyNameFilter))
			{
				continue;
			}
			if (GraphCoveredWidgetProperties.Contains(TPair<FName, FName>(WidgetName, PropertyName)))
			{
				continue;
			}

			FWidgetPropertyOverrideEntry& Origin = OutOrigins.AddDefaulted_GetRef();
			Origin.WidgetName = WidgetName;
			Origin.PropertyName = PropertyName.ToString();
			Origin.Source = EWidgetPropertyAssignmentSource::LegacyBinding;
			// No enable toggle on legacy bindings.
			Origin.ApplicationStatus = EWidgetPropertyApplicationStatus::Applied;
			Origin.SourceDetail = FString::Printf(TEXT("Widget=%s; legacy property binding via %s"), *Binding.ObjectName, *Binding.FunctionName.ToString());
		}
	}
}

TArray<FWidgetPropertyOverrideEntry> FWidgetPropertyOriginScanner::ScanOrigins(const UWidgetBlueprint* WidgetBlueprint,
	const TSet<TPair<FName, FName>>& GraphCoveredWidgetProperties, const FString& PropertyNameFilter, const FString& WidgetNameFilter)
{
	TArray<FWidgetPropertyOverrideEntry> Origins;
	if (!WidgetBlueprint || !WidgetBlueprint->WidgetTree)
	{
		return Origins;
	}

	// An inherited widget lives in an ancestor's tree and bindings, which run before the given blueprint's.
	// The layout starts at the nearest blueprint with a root; the widgets of a farther ancestor are not in it.
	const UWidgetBlueprint* TreeOwner = UWidgetBlueprintEditorSubsystem::FindWidgetTreeOwningBlueprint(WidgetBlueprint);
	bool bReachedTreeOwner = false;
	for (const UWidgetBlueprint* Blueprint : FWidgetPropertyTracer::GetWidgetBlueprintChain(WidgetBlueprint))
	{
		bReachedTreeOwner |= Blueprint == TreeOwner;
		if (bReachedTreeOwner && Blueprint->WidgetTree)
		{
			ScanClassDefaultArchetypeAndVariantOrigins(Blueprint, GraphCoveredWidgetProperties, PropertyNameFilter, WidgetNameFilter, Origins);
		}
		ScanLegacyBindingOrigins(Blueprint, GraphCoveredWidgetProperties, PropertyNameFilter, Origins);
	}
	// Always reported, even where a graph writes the property: an extension's write can apply after Construct.
	UE::WidgetAnalysis::Private::ForEachAnalysisExtension([WidgetBlueprint, &PropertyNameFilter, &Origins](const UE::WidgetAnalysis::FAnalysisExtension& Extension)
	{
		if (Extension.ReadPropertyOrigins)
		{
			Extension.ReadPropertyOrigins(*WidgetBlueprint, PropertyNameFilter, Origins);
		}
	});

	return Origins;
}
