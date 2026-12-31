// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "WidgetMVVMAnalysisExtension.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Bindings/MVVMBindingHelper.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Widget.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "IFieldNotificationClassDescriptor.h"
#include "INotifyFieldValueChanged.h"
#include "Kismet/KismetSystemLibrary.h"
#include "MVVMBlueprintPin.h"
#include "MVVMBlueprintView.h"
#include "MVVMBlueprintViewBinding.h"
#include "MVVMBlueprintViewConversionFunction.h"
#include "MVVMBlueprintViewEvent.h"
#include "MVVMDeveloperProjectSettings.h"
#include "MVVMEditorSubsystem.h"
#include "MVVMPropertyPath.h"
#include "MVVMSubsystem.h"
#include "MVVMViewModelBase.h"
#include "Templates/ValueOrError.h"
#include "Types/MVVMConversionFunctionValue.h"
#include "Types/MVVMFieldVariant.h"
#include "UObject/GarbageCollection.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "WidgetBlueprintAnalysisExtensions.h"
#include "WidgetBlueprint.h"
#include "WidgetMVVMBindingUtils.h"
#include "WidgetBlueprintAnalysisTypes.h"

namespace UE::WidgetAnalysis::MVVM
{
namespace
{
	// Resolves a dot-separated field path from RootStruct; nullptr if any hop isn't a property.
	const FProperty* ResolveLeafProperty(const UStruct* RootStruct, TArrayView<const FMVVMBlueprintFieldPath> FieldPaths)
	{
		const UStruct* CurrentStruct = RootStruct;
		const FProperty* LeafProperty = nullptr;
		for (const FMVVMBlueprintFieldPath& FieldPath : FieldPaths)
		{
			if (!CurrentStruct)
			{
				return nullptr;
			}

			const FProperty* Property = CurrentStruct->FindPropertyByName(FieldPath.GetRawFieldName());
			if (!Property)
			{
				return nullptr;
			}

			LeafProperty = Property;
			if (const FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(Property))
			{
				CurrentStruct = ObjectProperty->PropertyClass;
			}
			else if (const FStructProperty* StructProperty = CastField<FStructProperty>(Property))
			{
				CurrentStruct = StructProperty->Struct;
			}
			else
			{
				CurrentStruct = nullptr;
			}
		}
		return LeafProperty;
	}

	// Escalates Entry.Status to Misconfigured on a type mismatch. Disabled bindings are the caller's job.
	void ApplyVmBindingMisconfiguration(FWidgetConnectionEntry& Entry, const FMVVMBlueprintViewBinding& Binding,
		const FMVVMBlueprintPropertyPath& SourcePath, const UClass* ViewModelClass,
		const FResolvedMVVMDestination& Resolved, const UWidgetBlueprint* WidgetBlueprint)
	{
		Entry.Status = EWidgetConnectionStatus::Connected;

		const TArrayView<const FMVVMBlueprintFieldPath> SourceFieldPaths = SourcePath.GetFieldPaths();
		const UMVVMBlueprintViewConversionFunction* ConversionFunction = Binding.Conversion.GetConversionFunction(/*bSourceToDestination=*/true);
		// A conversion whose arguments are all literals or widget reads has no ViewModel to resolve.
		const bool bHasViewModelSource = !ConversionFunction || SourcePath.GetViewModelId().IsValid();

		if (!ViewModelClass && bHasViewModelSource)
		{
			// Unresolved ViewModel class (dirty, uncompiled Blueprint): nothing to type-check against.
			Entry.Status = EWidgetConnectionStatus::Misconfigured;
			Entry.Fixability = EWidgetConnectionFixability::Unknown;
			Entry.Fix = TEXT("This binding's ViewModel class reference is missing or unresolved. Fix the ViewModel context in the MVVM View before this binding can be evaluated.");
			return;
		}

		bool bConversionFunctionValid = true;
		if (ConversionFunction)
		{
			// Mirrors UMVVMBlueprintViewConversionFunction::IsValid. The function resolves outside the ignore scope, which must
			// not cover a member resolution that can follow redirects or load.
			const FMVVMBlueprintFunctionReference FunctionReference = ConversionFunction->GetConversionFunction();
			const UFunction* Function = FunctionReference.GetType() == EMVVMBlueprintFunctionReferenceType::Function
				? FunctionReference.GetFunction(WidgetBlueprint)
				: nullptr;
			const TSubclassOf<UK2Node> Node = FunctionReference.GetType() == EMVVMBlueprintFunctionReferenceType::Node
				? FunctionReference.GetNode()
				: TSubclassOf<UK2Node>();

			// The field selector permissions key classes by soft class path, which resolves to nothing during a package save,
			// so a disallowed function would pass. The classes are only found, never loaded.
			UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
			if (Function)
			{
				bConversionFunctionValid = UMVVMBlueprintViewConversionFunction::IsValidConversionFunction(WidgetBlueprint, Function);
			}
			else
			{
				bConversionFunctionValid = Node.Get() && GetDefault<UMVVMDeveloperProjectSettings>()->IsConversionFunctionAllowed(WidgetBlueprint, Node);
			}
		}
		if (ConversionFunction && (!bConversionFunctionValid || ConversionFunction->HasOrphanedPin()))
		{
			Entry.Status = EWidgetConnectionStatus::Misconfigured;
			Entry.Fixability = EWidgetConnectionFixability::Unknown;
			Entry.Fix = TEXT("This binding's conversion function is missing, no longer allowed, or has arguments that no longer match its signature. Reassign the conversion function in the MVVM View.");
			return;
		}

		if (!Resolved.bIsWidget || !Resolved.bIsProperty)
		{
			// Non-widget destination or setter-call leaf: nothing to type-check.
			return;
		}

		const UWidget* DestinationWidget = WidgetBlueprint->WidgetTree ? WidgetBlueprint->WidgetTree->FindWidget(Resolved.WidgetName) : nullptr;
		if (!DestinationWidget)
		{
			return;
		}

		// A conversion argument can be the ViewModel object itself, with no field to resolve.
		const bool bHasSourceField = !ConversionFunction || SourceFieldPaths.Num() > 0;
		const FProperty* SourceProperty = bHasSourceField ? ResolveLeafProperty(ViewModelClass, SourceFieldPaths) : nullptr;
		const FProperty* DestinationProperty = ResolveLeafProperty(DestinationWidget->GetClass(), Binding.DestinationPath.GetFieldPaths());
		const bool bSourceMissing = bHasSourceField && !SourceProperty;
		if (bSourceMissing || !DestinationProperty)
		{
			// Field no longer exists on its class (renamed or removed).
			Entry.Status = EWidgetConnectionStatus::Misconfigured;
			Entry.Fixability = EWidgetConnectionFixability::Unbridgeable;
			const FString MissingFieldName = bSourceMissing
				? (SourceFieldPaths.Num() > 0 ? SourceFieldPaths.Last().GetRawFieldName().ToString() : FString())
				: Resolved.FieldName.ToString();
			Entry.Fix = FString::Printf(TEXT("Binding's %s field '%s' does not resolve to a live property on the %s. Re-point this binding at a property that still exists."),
				bSourceMissing ? TEXT("source") : TEXT("destination"), *MissingFieldName, bSourceMissing ? TEXT("ViewModel") : TEXT("widget"));
			return;
		}

		// A multi-argument conversion has no single source type to compare with the destination, so
		// check its result instead; the destination can change after the conversion was assigned.
		if (ConversionFunction)
		{
			const UFunction* Function = ConversionFunction->GetConversionFunction().GetFunction(WidgetBlueprint);
			const FProperty* ReturnProperty = Function ? UE::MVVM::BindingHelper::GetReturnProperty(Function) : nullptr;
			const bool bReturnFits = !ReturnProperty || UE::MVVM::BindingHelper::ArePropertiesCompatible(ReturnProperty, DestinationProperty);
			if (!bReturnFits || !UE::MVVM::BindingHelper::IsValidForDestinationBinding(DestinationProperty))
			{
				Entry.Status = EWidgetConnectionStatus::Misconfigured;
				Entry.Fixability = EWidgetConnectionFixability::Unknown;
				Entry.Fix = FString::Printf(TEXT("This binding's conversion function result can't be written to '%s' (type mismatch or read-only destination). Reassign the conversion function or the destination in the MVVM View."),
					*DestinationProperty->GetName());
			}
			return;
		}

		const UMVVMSubsystem* MVVMSubsystem = GEngine ? GEngine->GetEngineSubsystem<UMVVMSubsystem>() : nullptr;
		if (!MVVMSubsystem)
		{
			return;
		}

		UMVVMSubsystem::FConstDirectionalBindingArgs Args;
		Args.SourceBinding = UE::MVVM::FMVVMConstFieldVariant(SourceProperty);
		Args.DestinationBinding = UE::MVVM::FMVVMConstFieldVariant(DestinationProperty);

		const TValueOrError<bool, FText> ValidResult = MVVMSubsystem->IsBindingValid(Args);
		const bool bValid = ValidResult.HasValue() && ValidResult.GetValue();
		if (bValid)
		{
			return;
		}

		Entry.Status = EWidgetConnectionStatus::Misconfigured;

		if (UE::MVVM::BindingHelper::ArePropertiesCompatible(SourceProperty, DestinationProperty))
		{
			// Rejected for a reason other than type mismatch (e.g. binding mode or a read-only destination).
			Entry.Fixability = EWidgetConnectionFixability::Unknown;
			Entry.Fix = FString::Printf(TEXT("Binding from '%s' to '%s' is reported invalid for a reason other than a type mismatch (e.g. binding mode or a read-only destination); inspect the binding's setup in the MVVM View."),
				*SourceProperty->GetName(), *DestinationProperty->GetName());
			return;
		}

		// Searching the conversion functions refreshes them, which finds packages and loads classes, so none is searched for during a save.
		// Both entry points refuse during garbage collection; that message is kept for any other caller.
		if (!UE::IsFindObjectAllowed())
		{
			Entry.Fixability = EWidgetConnectionFixability::Unknown;
			Entry.Fix = FString::Printf(TEXT("Binding from '%s' (%s) to '%s' (%s) has a type mismatch. %s"),
				*SourceProperty->GetName(), *SourceProperty->GetCPPType(), *DestinationProperty->GetName(), *DestinationProperty->GetCPPType(),
				IsGarbageCollectingAndLockingUObjectHashTables()
					? TEXT("A conversion function cannot be searched for while garbage collection is running; retry when it finishes.")
					: TEXT("A conversion function cannot be searched for while a package is saving; retry when the save finishes."));
			return;
		}

		const UMVVMEditorSubsystem* MVVMEditorSubsystem = GEditor ? GEditor->GetEditorSubsystem<UMVVMEditorSubsystem>() : nullptr;
		FMVVMBlueprintPinId SourceArgumentPin;
		const UE::MVVM::FConversionFunctionValue ConversionFunctionToAssign = MVVMEditorSubsystem
			? MVVMEditorSubsystem->FindAutoConversionFunction(WidgetBlueprint, SourceProperty, DestinationProperty, SourceArgumentPin)
			: UE::MVVM::FConversionFunctionValue();

		if (ConversionFunctionToAssign.IsValid())
		{
			// Two libraries can define a conversion of the same name (Conv_IntToText), so a function names its class.
			const FString ConversionName = ConversionFunctionToAssign.IsFunction()
				? FString::Printf(TEXT("%s::%s"), *ConversionFunctionToAssign.GetFunction()->GetOuterUClass()->GetName(), *ConversionFunctionToAssign.GetName())
				: ConversionFunctionToAssign.GetName();
			Entry.Fixability = EWidgetConnectionFixability::Fixable;
			Entry.Fix = FString::Printf(TEXT("Assign conversion function '%s' to bridge '%s' (%s) to '%s' (%s)."),
				*ConversionName, *SourceProperty->GetName(), *SourceProperty->GetCPPType(), *DestinationProperty->GetName(), *DestinationProperty->GetCPPType());
		}
		else
		{
			Entry.Fixability = EWidgetConnectionFixability::Unbridgeable;
			// The allowlist is project-specific; may be a false negative elsewhere.
			Entry.Fix = FString::Printf(TEXT("No conversion function in this project's allowlist converts '%s' (%s) to '%s' (%s) from that value alone."),
				*SourceProperty->GetName(), *SourceProperty->GetCPPType(), *DestinationProperty->GetName(), *DestinationProperty->GetCPPType());
		}
	}

	void PopulateVmFieldBindings(TArray<FWidgetConnectionEntry>& OutConnections, const UWidgetBlueprint* WidgetBlueprint)
	{
		UMVVMBlueprintView* View = FWidgetMVVMBindingUtils::FindView(WidgetBlueprint);
		if (!View)
		{
			return;
		}

		const TMap<FGuid, FViewModelIdentity> ViewModelIdentitiesById = FWidgetMVVMBindingUtils::BuildViewModelIdentitiesById(View);

		for (const FMVVMBlueprintViewBinding& Binding : View->GetBindings())
		{
			const FResolvedMVVMDestination Resolved = FWidgetMVVMBindingUtils::ResolveDestination(Binding.DestinationPath, WidgetBlueprint);

			// One row per ViewModel field the binding reads; a conversion can read several, or none.
			TArray<FMVVMBlueprintPropertyPath> SourcePaths = FWidgetMVVMBindingUtils::CollectSourcePaths(Binding, WidgetBlueprint);
			if (SourcePaths.IsEmpty())
			{
				SourcePaths.AddDefaulted();
			}

			for (const FMVVMBlueprintPropertyPath& SourcePath : SourcePaths)
			{
				const TArrayView<const FMVVMBlueprintFieldPath> SourceFieldPaths = SourcePath.GetFieldPaths();
				const FString SourceProperty = SourceFieldPaths.Num() > 0 ? SourceFieldPaths.Last().GetRawFieldName().ToString() : FString();
				const FViewModelIdentity* FoundViewModelIdentity = ViewModelIdentitiesById.Find(SourcePath.GetViewModelId());

				FWidgetConnectionEntry& Entry = OutConnections.AddDefaulted_GetRef();
				Entry.Kind = EWidgetConnectionKind::VMFieldBinding;
				Entry.ConnectionName = SourceProperty;
				Entry.ViewModel = FoundViewModelIdentity ? FoundViewModelIdentity->Name : FString();
				Entry.Widget = Resolved.bIsWidget ? Resolved.WidgetName.ToString() : FString();
				Entry.TargetVariable = Resolved.bIsWidget ? FString() : Resolved.HandlerName.ToString();
				Entry.DeclaredIn = TEXT("MVVM View");

				if (!Binding.bEnabled || !Binding.bCompile)
				{
					// A binding that never runs takes priority over misconfiguration.
					Entry.Status = EWidgetConnectionStatus::Unconnected;
				}
				else
				{
					ApplyVmBindingMisconfiguration(Entry, Binding, SourcePath, FoundViewModelIdentity ? FoundViewModelIdentity->Class : nullptr, Resolved, WidgetBlueprint);
				}
			}
		}
	}

	void PopulateMvvmEventBindings(TArray<FWidgetConnectionEntry>& OutConnections, const UWidgetBlueprint* WidgetBlueprint)
	{
		UMVVMBlueprintView* View = FWidgetMVVMBindingUtils::FindView(WidgetBlueprint);
		if (!View)
		{
			return;
		}

		for (const TObjectPtr<UMVVMBlueprintViewEvent>& Event : View->GetEvents())
		{
			if (!Event)
			{
				continue;
			}

			const FMVVMBlueprintPropertyPath& EventPath = Event->GetEventPath();
			const TArrayView<const FMVVMBlueprintFieldPath> EventFieldPaths = EventPath.GetFieldPaths();
			const bool bEventIsWidget = EventFieldPaths.Num() > 0
				&& EventPath.GetSource(WidgetBlueprint) == EMVVMBlueprintFieldPathSource::Widget;
			if (!bEventIsWidget)
			{
				// ViewModel/SelfContext-rooted sources aren't widget events.
				continue;
			}

			FWidgetConnectionEntry& Entry = OutConnections.AddDefaulted_GetRef();
			Entry.Kind = EWidgetConnectionKind::EventBinding;
			Entry.KindDetail = TEXT("mvvm");
			Entry.ConnectionName = EventFieldPaths.Last().GetRawFieldName().ToString();
			Entry.Widget = EventPath.GetWidgetName().ToString();
			Entry.DeclaredIn = TEXT("MVVM View");
			Entry.Handler = Event->GetDestinationPath().ToString(WidgetBlueprint, /*bUseDisplayName=*/false, /*bIncludeMetaData=*/false);
			Entry.Status = Event->bEnabled ? EWidgetConnectionStatus::Connected : EWidgetConnectionStatus::Unconnected;
		}
	}

	void AppendUnconnectedVmFields(TArray<FWidgetConnectionEntry>& OutConnections, const UWidgetBlueprint* WidgetBlueprint)
	{
		UMVVMBlueprintView* View = FWidgetMVVMBindingUtils::FindView(WidgetBlueprint);
		if (!View)
		{
			return;
		}

		const TMap<FGuid, FViewModelIdentity> ViewModelIdentitiesById = FWidgetMVVMBindingUtils::BuildViewModelIdentitiesById(View);

		TSet<TPair<FGuid, FName>> BoundFields;
		// A path is resolved against the Blueprint owning its binding: resolving one of a parent's legacy paths
		// against this Blueprint would migrate it to the wrong source.
		auto AddBoundFields = [&BoundFields](const FMVVMBlueprintViewBinding& Binding, const UWidgetBlueprint* OwningBlueprint)
		{
			for (const FMVVMBlueprintPropertyPath& SourcePath : FWidgetMVVMBindingUtils::CollectSourcePaths(Binding, OwningBlueprint))
			{
				// The ViewModel field is the first hop of a multi-hop path ("Inventory" in "Inventory.Count").
				const TArrayView<const FMVVMBlueprintFieldPath> SourceFieldPaths = SourcePath.GetFieldPaths();
				if (SourceFieldPaths.Num() > 0)
				{
					BoundFields.Add(TPair<FGuid, FName>(SourcePath.GetViewModelId(), SourceFieldPaths[0].GetRawFieldName()));
				}
			}
		};

		for (const FMVVMBlueprintViewBinding& Binding : View->GetBindings())
		{
			AddBoundFields(Binding, WidgetBlueprint);
		}

		// An inherited ViewModel field bound by a parent Widget Blueprint is connected too. It gets no row here: the
		// binding is reported by the parent's own map, the one View that owns it. A parent binding that is disabled or
		// not compiled connects nothing, so its field stays unconnected here, like a disabled local binding's row.
		// Walks the parent Blueprints like UMVVMBlueprintView::GetInheritedBindings, stopping at a native or cooked class.
		for (const UWidgetBlueprint* CurrentBlueprint = WidgetBlueprint; CurrentBlueprint && CurrentBlueprint->ParentClass;)
		{
			const UWidgetBlueprint* ParentBlueprint = Cast<UWidgetBlueprint>(CurrentBlueprint->ParentClass->ClassGeneratedBy);
			if (const UMVVMBlueprintView* ParentView = FWidgetMVVMBindingUtils::FindView(ParentBlueprint))
			{
				for (const FMVVMBlueprintViewBinding& Binding : ParentView->GetBindings())
				{
					if (Binding.bEnabled && Binding.bCompile)
					{
						AddBoundFields(Binding, ParentBlueprint);
					}
				}
			}
			CurrentBlueprint = ParentBlueprint;
		}

		for (const TPair<FGuid, FViewModelIdentity>& IdAndIdentity : ViewModelIdentitiesById)
		{
			// A ViewModel of a cooked ancestor has no Blueprint View, so the parent walk above can't see its bindings and
			// every field would look unbound.
			if (View->GetOwnerViewInHierarchy(IdAndIdentity.Key) == nullptr)
			{
				continue;
			}

			UClass* ViewModelClass = IdAndIdentity.Value.Class;
			const UObject* ViewModelCDO = ViewModelClass ? ViewModelClass->GetDefaultObject() : nullptr;
			const INotifyFieldValueChanged* FieldNotifier = Cast<INotifyFieldValueChanged>(ViewModelCDO);
			if (!FieldNotifier)
			{
				continue;
			}

			FieldNotifier->GetFieldNotificationDescriptor().ForEachField(ViewModelClass, [&BoundFields, &IdAndIdentity, &OutConnections](UE::FieldNotification::FFieldId FieldId)
			{
				if (!BoundFields.Contains(TPair<FGuid, FName>(IdAndIdentity.Key, FieldId.GetName())))
				{
					FWidgetConnectionEntry& Entry = OutConnections.AddDefaulted_GetRef();
					Entry.Kind = EWidgetConnectionKind::VMFieldBinding;
					Entry.ConnectionName = FieldId.GetName().ToString();
					Entry.ViewModel = IdAndIdentity.Value.Name;
					// Names the scope that would have declared the binding.
					Entry.DeclaredIn = TEXT("MVVM View");
					Entry.Status = EWidgetConnectionStatus::Unconnected;
				}
				return true;
			});
		}
	}

	// Keeps only VMFieldBinding rows bound to exactly ViewModelClass.
	TArray<FWidgetConnectionEntry> NarrowToViewModelClass(TArray<FWidgetConnectionEntry>&& AllConnections,
		const UWidgetBlueprint* WidgetBlueprint, const UClass* ViewModelClass)
	{
		// Includes ViewModels inherited from a parent Widget Blueprint, matching the rows of MapConnections.
		TSet<FString> MatchingViewModelNames;
		if (UMVVMBlueprintView* View = FWidgetMVVMBindingUtils::FindView(WidgetBlueprint))
		{
			for (const TPair<FGuid, FViewModelIdentity>& IdAndIdentity : FWidgetMVVMBindingUtils::BuildViewModelIdentitiesById(View))
			{
				if (IdAndIdentity.Value.Class == ViewModelClass)
				{
					MatchingViewModelNames.Add(IdAndIdentity.Value.Name);
				}
			}
		}

		TArray<FWidgetConnectionEntry> Narrowed;
		Narrowed.Reserve(AllConnections.Num());
		for (FWidgetConnectionEntry& Connection : AllConnections)
		{
			if (Connection.Kind == EWidgetConnectionKind::VMFieldBinding && MatchingViewModelNames.Contains(Connection.ViewModel))
			{
				Narrowed.Add(MoveTemp(Connection));
			}
		}
		return Narrowed;
	}

	// Mapping reads a Widget Blueprint's parent Views as well as its own, and PreSave may have changed any of them whose
	// package is saving, on this thread or another. Returns the nearest one, or nullptr.
	const UWidgetBlueprint* FindSavingWidgetBlueprintInChain(const UWidgetBlueprint* WidgetBlueprint)
	{
		for (const UWidgetBlueprint* Current = WidgetBlueprint; Current;
			Current = Cast<UWidgetBlueprint>(UBlueprint::GetBlueprintFromClass(Current->ParentClass)))
		{
			if (UE::IsSavingPackage(Current->GetPackage()))
			{
				return Current;
			}
		}
		return nullptr;
	}

	// Whether WidgetBlueprint's MVVM View has a ViewModelClass context, including one inherited from a parent Widget Blueprint
	// as NarrowToViewModelClass does.
	bool DeclaresViewModelClass(const UWidgetBlueprint* WidgetBlueprint, const UClass* ViewModelClass)
	{
		UMVVMBlueprintView* View = FWidgetMVVMBindingUtils::FindView(WidgetBlueprint);
		if (!View)
		{
			return false;
		}

		for (const TPair<FGuid, FViewModelIdentity>& IdAndIdentity : FWidgetMVVMBindingUtils::BuildViewModelIdentitiesById(View))
		{
			if (IdAndIdentity.Value.Class == ViewModelClass)
			{
				return true;
			}
		}
		return false;
	}

	// Always reported: an MVVM binding can apply after Construct.
	void ReadViewBindingOrigins(const UWidgetBlueprint& WidgetBlueprint, const FStringView PropertyNameFilter, TArray<FWidgetPropertyOverrideEntry>& OutOrigins)
	{
		UMVVMBlueprintView* View = FWidgetMVVMBindingUtils::FindView(&WidgetBlueprint);
		if (!View)
		{
			return;
		}

		const TMap<FGuid, FViewModelIdentity> ViewModelIdentitiesById = FWidgetMVVMBindingUtils::BuildViewModelIdentitiesById(View);

		for (const FMVVMBlueprintViewBinding& Binding : View->GetBindings())
		{
			const FResolvedMVVMDestination Resolved = FWidgetMVVMBindingUtils::ResolveDestination(Binding.DestinationPath, &WidgetBlueprint);
			if (!Resolved.bIsWidget || !Resolved.bIsProperty)
			{
				continue;
			}

			const FString PropertyName = Resolved.FieldName.ToString();
			if (!PropertyNameFilter.IsEmpty() && !PropertyNameFilter.Equals(PropertyName, ESearchCase::IgnoreCase))
			{
				continue;
			}

			// A conversion function can read several ViewModel fields; list each as ViewModel.Field.
			TArray<FString> SourceNames;
			for (const FMVVMBlueprintPropertyPath& SourcePath : FWidgetMVVMBindingUtils::CollectSourcePaths(Binding, &WidgetBlueprint))
			{
				const TArrayView<const FMVVMBlueprintFieldPath> SourceFieldPaths = SourcePath.GetFieldPaths();
				const FString SourceFieldName = SourceFieldPaths.Num() > 0 ? SourceFieldPaths.Last().GetRawFieldName().ToString() : FString();
				const FViewModelIdentity* ViewModelIdentity = ViewModelIdentitiesById.Find(SourcePath.GetViewModelId());
				SourceNames.Add(FString::Printf(TEXT("%s.%s"), ViewModelIdentity ? *ViewModelIdentity->Name : TEXT(""), *SourceFieldName));
			}

			FWidgetPropertyOverrideEntry& Origin = OutOrigins.AddDefaulted_GetRef();
			Origin.WidgetName = Resolved.WidgetName;
			Origin.PropertyName = PropertyName;
			Origin.Source = EWidgetPropertyAssignmentSource::MVVMBinding;
			// A disabled or uncompiled binding never pushes a value; any other can't be confirmed statically.
			Origin.ApplicationStatus = Binding.bEnabled && Binding.bCompile ? EWidgetPropertyApplicationStatus::DeclaredButUnconfirmed : EWidgetPropertyApplicationStatus::KnownNotApplied;
			Origin.SourceDetail = FString::Printf(TEXT("Widget=%s; MVVM binding from ViewModel=%s"),
				*Resolved.WidgetName.ToString(), *FString::Join(SourceNames, TEXT(", ")));
		}
	}

	// A parent's bindings apply before the child's, so they are read first. Stops at a native or cooked class, which has no source View.
	void ReadBindingOrigins(const UWidgetBlueprint& WidgetBlueprint, const FStringView PropertyNameFilter, TArray<FWidgetPropertyOverrideEntry>& OutOrigins)
	{
		TArray<const UWidgetBlueprint*> BlueprintChain;
		for (const UWidgetBlueprint* Current = &WidgetBlueprint; Current;
			Current = Current->ParentClass ? Cast<UWidgetBlueprint>(Current->ParentClass->ClassGeneratedBy) : nullptr)
		{
			BlueprintChain.Insert(Current, 0);
		}

		for (const UWidgetBlueprint* Blueprint : BlueprintChain)
		{
			ReadViewBindingOrigins(*Blueprint, PropertyNameFilter, OutOrigins);
		}
	}

	void ReadBoundProperties(const UWidgetBlueprint& WidgetBlueprint, TSet<TPair<FName, FName>>& OutBoundProperties)
	{
		const UMVVMBlueprintView* View = FWidgetMVVMBindingUtils::FindView(&WidgetBlueprint);
		if (!View)
		{
			return;
		}

		for (const FMVVMBlueprintViewBinding& Binding : View->GetBindings())
		{
			// A disabled or uncompiled binding never pushes a value.
			if (!Binding.bEnabled || !Binding.bCompile)
			{
				continue;
			}

			const FResolvedMVVMDestination Resolved = FWidgetMVVMBindingUtils::ResolveDestination(Binding.DestinationPath, &WidgetBlueprint);
			if (!Resolved.bIsWidget)
			{
				continue;
			}

			// A setter destination (SetColorAndOpacity) drives the property it sets.
			FString PropertyName = Resolved.FieldName.ToString();
			if (!Resolved.bIsProperty)
			{
				PropertyName.RemoveFromStart(TEXT("Set"), ESearchCase::CaseSensitive);
			}
			OutBoundProperties.Add(TPair<FName, FName>(Resolved.WidgetName, FName(*PropertyName)));
		}
	}

	void ReadConnections(const UWidgetBlueprint& WidgetBlueprint, TArray<FWidgetConnectionEntry>& OutConnections)
	{
		PopulateVmFieldBindings(OutConnections, &WidgetBlueprint);
		PopulateMvvmEventBindings(OutConnections, &WidgetBlueprint);
		AppendUnconnectedVmFields(OutConnections, &WidgetBlueprint);
	}

	// For a native class the package is its module's script package, so referencers include widgets that only use other
	// types of that module; the View check below drops them.
	bool MapViewModelConnections(const UClass& ViewModelClass, TArray<FViewModelWidgetConnections>& OutWidgets)
	{
		if (!ViewModelClass.IsChildOf<UMVVMViewModelBase>())
		{
			return false;
		}

		// Enumerating in-memory assets finds objects, which FIsSavingPackageIgnoreScope cannot make safe while garbage collection holds the object hash lock.
		if (IsGarbageCollectingAndLockingUObjectHashTables())
		{
			UKismetSystemLibrary::RaiseScriptError(TEXT("GetViewModelConnectionMap: ViewModel connections cannot be mapped while garbage collection is running; retry when it finishes"));
			return true;
		}
		const bool bIsSavingPackage = UE::IsSavingPackage();
		const int32 WidgetCountBeforeMapping = OutWidgets.Num();

		const UPackage* ViewModelPackage = ViewModelClass.GetPackage();
		IAssetRegistry* AssetRegistryPtr = IAssetRegistry::Get();
		if (!ViewModelPackage || !AssetRegistryPtr)
		{
			return true;
		}
		IAssetRegistry& AssetRegistry = *AssetRegistryPtr;

		TArray<FName> ReferencerPackageNames;
		AssetRegistry.GetReferencers(ViewModelPackage->GetFName(), ReferencerPackageNames,
			UE::AssetRegistry::EDependencyCategory::Package);

		const FTopLevelAssetPath WidgetBlueprintClassPath = UWidgetBlueprint::StaticClass()->GetClassPathName();

		for (FName ReferencerPackageName : ReferencerPackageNames)
		{
			TArray<FAssetData> Assets;
			{
				// The registry's in-memory enumeration only reads the found objects, nothing is written into the saving package.
				UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
				AssetRegistry.GetAssetsByPackageName(ReferencerPackageName, Assets);
			}
			for (const FAssetData& Asset : Assets)
			{
				// Widget Blueprints only.
				if (Asset.AssetClassPath != WidgetBlueprintClassPath)
				{
					continue;
				}

				const UWidgetBlueprint* ReferencingWidgetBlueprint = nullptr;
				if (bIsSavingPackage)
				{
					// An already loaded Widget Blueprint is only read, so finding it is safe; loading one during a package write is not.
					{
						UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
						ReferencingWidgetBlueprint = Cast<UWidgetBlueprint>(Asset.FastGetAsset(/*bLoad=*/false));
					}
					if (!ReferencingWidgetBlueprint)
					{
						UKismetSystemLibrary::RaiseScriptError(FString::Printf(
							TEXT("GetViewModelConnectionMap: Widget Blueprint %s cannot be loaded while a package is saving; retry when the save finishes"),
							*Asset.GetSoftObjectPath().ToString()));
						// A refusal drops the widgets this extension mapped before it, so they cannot be read as a complete answer.
						OutWidgets.SetNum(WidgetCountBeforeMapping);
						return true;
					}
				}
				else
				{
					ReferencingWidgetBlueprint = Cast<UWidgetBlueprint>(Asset.GetAsset());
				}
				// Resolving a binding can also write fix-ups into the Widget Blueprint that declares it.
				if (const UWidgetBlueprint* SavingBlueprint = ReferencingWidgetBlueprint ? FindSavingWidgetBlueprintInChain(ReferencingWidgetBlueprint) : nullptr)
				{
					if (SavingBlueprint == ReferencingWidgetBlueprint)
					{
						UKismetSystemLibrary::RaiseScriptError(FString::Printf(
							TEXT("GetViewModelConnectionMap: Widget Blueprint %s cannot be read while its package is saving; retry when the save finishes"),
							*Asset.GetSoftObjectPath().ToString()));
					}
					else
					{
						UKismetSystemLibrary::RaiseScriptError(FString::Printf(
							TEXT("GetViewModelConnectionMap: Widget Blueprint %s cannot be read while the package of its ancestor %s is saving; retry when the save finishes"),
							*Asset.GetSoftObjectPath().ToString(), *SavingBlueprint->GetPathName()));
					}
					OutWidgets.SetNum(WidgetCountBeforeMapping);
					return true;
				}
				if (!ReferencingWidgetBlueprint || !DeclaresViewModelClass(ReferencingWidgetBlueprint, &ViewModelClass))
				{
					continue;
				}

				FViewModelWidgetConnections& WidgetConnections = OutWidgets.AddDefaulted_GetRef();
				WidgetConnections.WidgetPath = Asset.GetSoftObjectPath().ToString();
				WidgetConnections.Connections = NarrowToViewModelClass(UE::WidgetAnalysis::MapConnections(*ReferencingWidgetBlueprint), ReferencingWidgetBlueprint, &ViewModelClass);
			}
		}

		return true;
	}
}

FAnalysisExtensionHandle RegisterExtension()
{
	FAnalysisExtension Extension;
	Extension.ReadPropertyOrigins = &ReadBindingOrigins;
	Extension.ReadBoundProperties = &ReadBoundProperties;
	Extension.ReadConnections = &ReadConnections;
	Extension.MapSourceClassConnections = &MapViewModelConnections;
	return RegisterAnalysisExtension(MoveTemp(Extension));
}
}
