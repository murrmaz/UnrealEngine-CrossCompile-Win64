// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseAssetReferenceConverter.h"

#include "AssetRegistry/AssetData.h"
#include "Assets/AssetTypes.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "GameFramework/Actor.h"
#include "PropertyAccessCheck.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "UObject/Class.h"
#include "UObject/Object.h"
#include "UObject/OverridableManager.h"
#include "UObject/PropertyOptional.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "VerseAssetEditorUtils.h"

namespace UE::VerseAssetReferenceConverter::Private
{
	using UE::ToolsetRegistry::FToolsetJsonImportResult;

	// The object property behind a Verse asset reference field, looking through a `?asset` option, or null for any other field.
	const FObjectProperty* AssetReferenceProperty(const FProperty* Property)
	{
		const FOptionalProperty* OptionalProperty = CastField<FOptionalProperty>(Property);
		const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(OptionalProperty ? OptionalProperty->GetValueProperty() : Property);
		const UClass* PropertyClass = ObjectProperty ? ObjectProperty->PropertyClass.Get() : nullptr;
		return PropertyClass && PropertyClass->IsChildOf(UVerseAssetPtr::StaticClass()) ? ObjectProperty : nullptr;
	}

	bool StringMeansClear(const FString& RefPath)
	{
		return RefPath.IsEmpty() ||
			RefPath.Equals(TEXT("None"), ESearchCase::IgnoreCase) ||
			RefPath.Equals(TEXT("null"), ESearchCase::IgnoreCase);
	}

	TSharedRef<FJsonValue> MakeReferenceJson(const FString& RefPath)
	{
		const TSharedRef<FJsonObject> Reference = MakeShared<FJsonObject>();
		Reference->SetStringField(TEXT("refPath"), RefPath);
		return MakeShared<FJsonValueObject>(Reference);
	}

	// {"refPath": "<path>"} or a bare string carries a path. Null, an empty path, "None" and "null" clear.
	// False for any other shape, including an object whose refPath is missing or not a string, which would otherwise read as a clear.
	bool ReadRefPath(const FJsonValue& JsonValue, FString& OutRefPath, bool& bOutClears)
	{
		const TSharedPtr<FJsonObject>* AsObject = nullptr;
		if (JsonValue.TryGetObject(AsObject))
		{
			const TSharedPtr<FJsonValue> RefPathValue = (*AsObject)->TryGetField(TEXT("refPath"));
			if (!RefPathValue.IsValid() || (RefPathValue->Type != EJson::String && RefPathValue->Type != EJson::Null))
			{
				return false;
			}
			if (RefPathValue->Type == EJson::String)
			{
				OutRefPath = RefPathValue->AsString();
			}
		}
		else if (JsonValue.Type == EJson::String)
		{
			OutRefPath = JsonValue.AsString();
		}
		else if (JsonValue.Type != EJson::Null)
		{
			return false;
		}
		bOutClears = StringMeansClear(OutRefPath);
		return true;
	}

	// A plain field has no null state, so clearing points it at an unbound wrapper of its own.
	// A generated Verse class constructs bound to its default asset, so the fresh wrapper is unbound explicitly.
	UVerseAssetPtr* NewUnboundWrapper(UObject* Outer, const UClass* WrapperClass)
	{
		UVerseAssetPtr* Wrapper = NewObject<UVerseAssetPtr>(Outer, WrapperClass, NAME_None, RF_Transactional | Outer->GetMaskedFlags(RF_PropagateToSubObjects));
		Wrapper->SetAssetPath(FString());
		if (FOverridableManager::Get().IsEnabled(Wrapper))
		{
			FOverridableManager::Get().OverrideAllObjectProperties(Wrapper);
		}
		return Wrapper;
	}

	FToolsetJsonImportResult ClearPlainReference(UObject* Outer, const FString& FieldName, const FObjectProperty* ObjectProperty, void* Slot, const UVerseAssetPtr* Existing)
	{
		if (Existing && Existing->GetSoftObjectPath().IsNull() && Existing->IsInOuter(Outer))
		{
			return FToolsetJsonImportResult::Imported();
		}
		const UClass* UnboundClass = Existing ? Existing->GetClass() : ObjectProperty->PropertyClass.Get();
		if (UnboundClass->HasAnyClassFlags(CLASS_Abstract))
		{
			return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' is declared as the abstract type %s and has no empty wrapper to fall back to."),
				*FieldName, *UnboundClass->GetName()));
		}
		ObjectProperty->SetObjectPropertyValue(Slot, NewUnboundWrapper(Outer, UnboundClass));
		return FToolsetJsonImportResult::Imported();
	}

	// Resolves the asset at TargetPath into the wrapper the field should point at. OutNewWrapper stays null when
	// Existing already holds that asset, so the caller leaves the field alone.
	FToolsetJsonImportResult BindAsset(UObject* Outer, const FString& FieldName, const FObjectProperty* ObjectProperty, const UVerseAssetPtr* Existing,
		const FSoftObjectPath& TargetPath, UVerseAssetPtr*& OutNewWrapper)
	{
		OutNewWrapper = nullptr;
		UObject* Target = TargetPath.ResolveObject();
		if (!Target)
		{
			Target = TargetPath.TryLoad();
		}
		if (!Target)
		{
			return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("Nothing found at '%s' to assign to '%s'."), *TargetPath.ToString(), *FieldName));
		}
		if (Target->IsA(ObjectProperty->PropertyClass))
		{
			return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' is the holder '%s' keeps its reference in, not something it can point at; give the asset path instead."),
				*TargetPath.ToString(), *FieldName));
		}
		if (Target->IsA<AActor>())
		{
			return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' is a placed actor; '%s' takes an asset."), *TargetPath.ToString(), *FieldName));
		}
		if (!Target->IsAsset())
		{
			return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' is not an asset; '%s' takes one."), *TargetPath.ToString(), *FieldName));
		}
		const UClass* AcceptedClass = ObjectProperty->PropertyClass->GetDefaultObject<UVerseAssetPtr>()->GetAssetStaticClass();
		if (AcceptedClass && !Target->IsA(AcceptedClass))
		{
			return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' is a %s; '%s' takes a %s."),
				*TargetPath.ToString(), *Target->GetClass()->GetName(), *FieldName, *AcceptedClass->GetName()));
		}

		// Changing the asset path alone would keep the previous asset's Verse class and parameters.  As with the picker, though,
		// assigning an asset doesn't opt the field into the asset's reflected class: that forces a MID per slot, so it's left to
		// the details panel's Enable Parameters button.  Writing back the asset a field already holds keeps whatever class it
		// has, so parameters enabled on it survive.
		const FAssetData TargetData(Target);
		const bool bReplacesExistingAsset = Existing && Existing->GetSoftObjectPath() != TargetData.GetSoftObjectPath();
		const bool bKeepsExistingClass = Existing && !bReplacesExistingAsset && Existing->IsA(ObjectProperty->PropertyClass);

		// A kept class only reaches NewVerseAsset when Existing belongs to another outer, such as a prefab template's
		// wrapper, so the new wrapper takes its parameter values along with its class.
		bool bCopyMatchingParams = bKeepsExistingClass;

		// Also as with the picker, a field that has parameters enabled keeps them when the incoming asset shares any, so
		// swapping one material for another that implements the same interface doesn't discard values already set up.
		const UClass* WrapperClass = nullptr;
		if (bKeepsExistingClass)
		{
			WrapperClass = Existing->GetClass();
		}
		else
		{
			const TArray<TObjectKey<UClass>> BaseClasses = { UE::VerseAssetsEditor::GetVerseAssetBaseClass(ObjectProperty->PropertyClass) };
			WrapperClass = UE::VerseAssetsEditor::ChooseWrapperClassForAssignment(
				bReplacesExistingAsset ? Existing->GetClass() : nullptr, BaseClasses, TargetData, bCopyMatchingParams);
		}
		WrapperClass = WrapperClass ? WrapperClass : ObjectProperty->PropertyClass.Get();
		if (WrapperClass->HasAnyClassFlags(CLASS_Abstract))
		{
			// The existing class may belong to one specific asset, so only reuse it for that same asset.
			if (!Existing || Existing->GetSoftObjectPath() != TargetData.GetSoftObjectPath())
			{
				return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' is declared as the abstract type %s, and '%s' has no Verse class of its own to hold it; assign a value for this asset in Verse first."),
					*FieldName, *WrapperClass->GetName(), *TargetPath.ToString()));
			}
			if (const UClass* ExistingAccepts = Existing->GetAssetStaticClass(); ExistingAccepts && !Target->IsA(ExistingAccepts))
			{
				return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' is a %s; '%s' holds a %s, which takes a %s."), *TargetPath.ToString(),
					*Target->GetClass()->GetName(), *FieldName, *Existing->GetClass()->GetName(), *ExistingAccepts->GetName()));
			}
			WrapperClass = Existing->GetClass();
		}

		// The pointer is kept, so the library sees an unchanged value and a write-back preserves edited parameters.
		if (Existing && Existing->GetClass() == WrapperClass && Existing->IsInOuter(Outer) &&
			Existing->GetSoftObjectPath() == TargetData.GetSoftObjectPath())
		{
			return FToolsetJsonImportResult::Imported();
		}

		if (!UE::PropertyEditor::CanReferenceAsset(Outer, TargetData.GetSoftObjectPath()))
		{
			return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' can't be referenced from '%s': the project's asset reference rules refuse it."),
				*TargetPath.ToString(), *Outer->GetPathName()));
		}

		// The wrapper keeps the factory's <Class>_N name, which collides with the template's wrapper when both are first of their class.
		// Prefab reinstancing matches sub-objects by name (FObjectInstancingGraph::GetInstancedSubobject),
		// so a collided override is dropped once the template's namesake is replaced by a wrapper of another Verse class.
		// The picker is exposed the same way: UE-402610.
		OutNewWrapper = UE::VerseAssetsEditor::NewVerseAsset(Outer, WrapperClass, TargetData);
		if (bCopyMatchingParams)
		{
			UE::VerseAssetsEditor::CopyMatchingParams(Existing, OutNewWrapper);
		}
		return FToolsetJsonImportResult::Imported();
	}
}

FString FVerseAssetReferenceConverter::GetName() const
{
	static FString Name(TEXT("VerseAssetReferenceConverter"));
	return Name;
}

bool FVerseAssetReferenceConverter::CanConvertProperty(TNotNull<const FProperty*> Property)
{
	using namespace UE::VerseAssetReferenceConverter::Private;
	return AssetReferenceProperty(Property) != nullptr;
}

TSharedPtr<FJsonObject> FVerseAssetReferenceConverter::PropertyToJsonSchema(TNotNull<const FProperty*> Property)
{
	using namespace UE::VerseAssetReferenceConverter::Private;

	const TSharedRef<FJsonObject> RefPath = MakeShared<FJsonObject>();
	RefPath->SetStringField(TEXT("type"), TEXT("string"));
	const TSharedRef<FJsonObject> Properties = MakeShared<FJsonObject>();
	Properties->SetObjectField(TEXT("refPath"), RefPath);
	const TSharedRef<FJsonObject> Schema = MakeShared<FJsonObject>();
	Schema->SetStringField(TEXT("type"), TEXT("object"));
	Schema->SetObjectField(TEXT("properties"), Properties);
	// Titled by the asset class the field accepts, which is what a caller passes, not by the wrapper class it stores.
	const UClass* AcceptedClass = AssetReferenceProperty(Property)->PropertyClass->GetDefaultObject<UVerseAssetPtr>()->GetAssetStaticClass();
	Schema->SetStringField(TEXT("title"), (AcceptedClass ? AcceptedClass : UObject::StaticClass())->GetPathName());
	return Schema;
}

TSharedPtr<FJsonValue> FVerseAssetReferenceConverter::PropertyToDefault(TNotNull<const FProperty*> Property, const FString& DefaultString)
{
	using namespace UE::VerseAssetReferenceConverter::Private;

	if (StringMeansClear(DefaultString))
	{
		return MakeShared<FJsonValueNull>();
	}
	return MakeReferenceJson(DefaultString);
}

TSharedPtr<FJsonValue> FVerseAssetReferenceConverter::PropertyToJsonData(TNotNull<FProperty*> Property, const void* Value)
{
	using namespace UE::VerseAssetReferenceConverter::Private;

	const FObjectProperty* ObjectProperty = AssetReferenceProperty(Property);
	const FOptionalProperty* OptionalProperty = CastField<FOptionalProperty>(Property);
	const void* Slot = OptionalProperty ? OptionalProperty->GetValuePointerForReadIfSet(Value) : Value;
	const UVerseAssetPtr* Wrapper = Slot ? Cast<UVerseAssetPtr>(ObjectProperty->GetObjectPropertyValue(Slot)) : nullptr;
	const FSoftObjectPath AssetPath = Wrapper ? Wrapper->GetSoftObjectPath() : FSoftObjectPath();
	if (AssetPath.IsNull())
	{
		return MakeShared<FJsonValueNull>();
	}
	return MakeReferenceJson(AssetPath.ToString());
}

UE::ToolsetRegistry::FToolsetJsonImportResult FVerseAssetReferenceConverter::JsonDataToProperty(const TSharedPtr<FJsonValue>& JsonValue, TNotNull<FProperty*> Property,
	void* OutValue, const UE::ToolsetRegistry::FToolsetJsonImportContext& Context)
{
	using namespace UE::VerseAssetReferenceConverter::Private;

	const FString FieldName = Property->GetAuthoredName();
	const FObjectProperty* ObjectProperty = AssetReferenceProperty(Property);
	const FOptionalProperty* OptionalProperty = CastField<FOptionalProperty>(Property);
	if (!Context.Outer)
	{
		return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' is an asset reference and needs an owning object to hold it."), *FieldName));
	}
	// Binding an asset finds or loads it and creates the wrapper the field points at, which is fatal while a package is
	// saving or garbage collection holds the object hash lock.
	if (!UE::IsFindObjectAllowed())
	{
		return FToolsetJsonImportResult::Rejected(UE::ToolsetRegistry::MakeUnsafeReadError(FString::Printf(TEXT("'%s'"), *FieldName), TEXT("assigned")));
	}
	FString RefPath;
	bool bClears = false;
	if (!ReadRefPath(*JsonValue, RefPath, bClears))
	{
		return FToolsetJsonImportResult::Rejected(FString::Printf(TEXT("'%s' takes {\"refPath\": \"<asset path>\"}, or null to clear."), *FieldName));
	}

	const void* ReadSlot = OptionalProperty ? OptionalProperty->GetValuePointerForReadIfSet(OutValue) : OutValue;
	const UVerseAssetPtr* Existing = ReadSlot ? Cast<UVerseAssetPtr>(ObjectProperty->GetObjectPropertyValue(ReadSlot)) : nullptr;
	if (bClears)
	{
		// An option has an empty state of its own, a plain field does not.
		if (OptionalProperty)
		{
			OptionalProperty->MarkUnset(OutValue);
			return FToolsetJsonImportResult::Imported();
		}
		return ClearPlainReference(Context.Outer, FieldName, ObjectProperty, OutValue, Existing);
	}

	UVerseAssetPtr* NewWrapper = nullptr;
	const FToolsetJsonImportResult BindResult = BindAsset(Context.Outer, FieldName, ObjectProperty, Existing, FSoftObjectPath(RefPath), NewWrapper);
	if (BindResult.Outcome != UE::ToolsetRegistry::EToolsetJsonImportOutcome::Imported)
	{
		return BindResult;
	}
	if (NewWrapper)
	{
		// Marked set only once the bind is accepted, so a rejected write leaves an unset option unset.
		void* WriteSlot = OptionalProperty ? OptionalProperty->MarkSetAndGetInitializedValuePointerToReplace(OutValue) : OutValue;
		ObjectProperty->SetObjectPropertyValue(WriteSlot, NewWrapper);
	}
	return FToolsetJsonImportResult::Imported();
}
