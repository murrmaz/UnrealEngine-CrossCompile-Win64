// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ToolsetJson.h"
#include "SoftObjectPathSafePrivate.h"

#if WITH_EDITOR
#include "Editor.h"
#endif
#include "JsonGlobals.h"
#include "JsonObjectConverter.h"
#include "JsonObjectStructInterface.h"
#include "Dom/JsonValue.h"
#include "JsonSchema/JsonSchemaGenerator.h"
#include "Logging/LogScopedVerbosityOverride.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringOutputDevice.h"
#include "Modules/ModuleManager.h"
#include "Misc/AssertionMacros.h"
#include "Misc/PackageName.h"
#include "StructUtils/InstancedStruct.h"
#include "UObject/GarbageCollection.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "UObject/SoftObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include "AsyncFunctionResult/AsyncFunctionResult.h"
#include "ToolsetRegistry/JsonConversion.h"
#include "ToolsetRegistry/PropertyAccessors.h"
#include "ToolsetRegistry/RaiseScriptError.h"
#include "ToolsetRegistry/ToolsetJsonConverter.h"
#include "ToolsetRegistry/ToolsetRegistry.h"

namespace
{
	// Use RequiredModules::EnsureLoaded() to lazily load required modules.
	class RequiredModules
	{
	private:
		RequiredModules()
		{
#if WITH_EDITOR
			FModuleManager::Get().LoadModuleChecked(TEXT("JsonUtilitiesEditor"));
#endif
		}

	public:
		static void EnsureLoaded()
		{
			// Construct a singleton to ensure required modules are loaded for methods
			// in this class.
			static RequiredModules Load;
		}
	};

	bool PrepareInstanceDefault(const FJsonObject& Schema, FJsonValue& Value)
	{
		const TArray<TSharedPtr<FJsonValue>>* EnumValues = nullptr;
		if (Schema.TryGetArrayField(TEXT("enum"), EnumValues) && !EnumValues->ContainsByPredicate([&Value](const TSharedPtr<FJsonValue>& EnumValue)
		{
			return FJsonValue::CompareEqual(*EnumValue, Value);
		}))
		{
			return false;
		}

		const TSharedPtr<FJsonObject>* ObjectValue = nullptr;
		if (Value.TryGetObject(ObjectValue))
		{
			const TSharedPtr<FJsonObject>* Properties = nullptr;
			const TSharedPtr<FJsonObject>* AdditionalProperties = nullptr;
			Schema.TryGetObjectField(TEXT("properties"), Properties);
			Schema.TryGetObjectField(TEXT("additionalProperties"), AdditionalProperties);
			bool bAllowAdditionalProperties = false;
			Schema.TryGetBoolField(TEXT("additionalProperties"), bAllowAdditionalProperties);
			for (auto It = (*ObjectValue)->Values.CreateIterator(); It; ++It)
			{
				const TSharedPtr<FJsonObject>* PropertySchema = nullptr;
				if (!Properties || !(*Properties)->TryGetObjectField(It.Key(), PropertySchema))
				{
					PropertySchema = AdditionalProperties;
					if (!PropertySchema && !bAllowAdditionalProperties)
					{
						// Struct defaults follow the schema's field filter; maps explicitly describe additional properties.
						It.RemoveCurrent();
						continue;
					}
				}

				if (PropertySchema && !PrepareInstanceDefault(**PropertySchema, *It.Value()))
				{
					return false;
				}
			}
		}

		const TArray<TSharedPtr<FJsonValue>>* ArrayValue = nullptr;
		const TSharedPtr<FJsonObject>* Items = nullptr;
		if (Value.TryGetArray(ArrayValue) && Schema.TryGetObjectField(TEXT("items"), Items))
		{
			for (const TSharedPtr<FJsonValue>& Item : *ArrayValue)
			{
				if (!PrepareInstanceDefault(**Items, *Item))
				{
					return false;
				}
			}
		}

		return true;
	}

	void SetInstanceDefaults(const TSharedRef<FJsonObject>& Schema, const TSharedPtr<FJsonValue>& Value)
	{
		// Hidden enum values can serialize successfully but cannot be supplied back through the schema.
		// Omit a containing default too when one of its exposed enum values is invalid.
		if (Value && PrepareInstanceDefault(*Schema, *Value))
		{
			Schema->SetField(TEXT("default"), Value);
		}
		else
		{
			Schema->RemoveField(TEXT("default"));
		}

		const TSharedPtr<FJsonObject>* Properties = nullptr;
		if (Schema->TryGetObjectField(TEXT("properties"), Properties))
		{
			const TSharedPtr<FJsonObject>* ObjectValue = nullptr;
			const bool bHasObjectValue = Value && Value->TryGetObject(ObjectValue);
			for (const auto& Entry : (*Properties)->Values)
			{
				const TSharedPtr<FJsonObject>* PropertySchema = nullptr;
				if (Entry.Value->TryGetObject(PropertySchema))
				{
					SetInstanceDefaults(PropertySchema->ToSharedRef(), bHasObjectValue ? (*ObjectValue)->TryGetField(Entry.Key) : nullptr);
				}
			}
		}
	}
}

namespace UE::ToolsetRegistry::Internal::ToolsetJson
{

EPropertyFlags GetCheckFlags(bool UserVisiblePropertiesOnly)
{
	EPropertyFlags CheckFlags = CPF_None;
	if (UserVisiblePropertiesOnly)
	{
		CheckFlags = CPF_BlueprintVisible | CPF_BlueprintAssignable;
#if WITH_EDITOR
		if (GEditor)
		{
			CheckFlags |= CPF_Edit;
		}
#endif
	}
	return CheckFlags;
}

TSharedPtr<FJsonValue> CustomExport(FProperty* Property, const void* Value);

// CustomExport for a schema default. A null reference held as a map value is written as "None", which imports as null:
// the JSON map importer skips a null value, so applying the default would otherwise drop the key. Remove once UE-418285
// fixes the importer.
TSharedPtr<FJsonValue> CustomExportSchemaDefault(FProperty* Property, const void* Value)
{
	const FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(Property);
	if (ObjectProperty && Property->GetOwner<FMapProperty>())
	{
		const bool bIsNull = Property->IsA<FSoftObjectProperty>()
			? static_cast<const FSoftObjectPtr*>(Value)->IsNull()
			: ObjectProperty->GetObjectPropertyValue(Value) == nullptr;
		if (bIsNull)
		{
			return MakeShared<FJsonValueString>(TEXT("None"));
		}
	}
	return CustomExport(Property, Value);
}

// This method generates customizes the default JSON schema generation logic in a way that is easier for an
// LLM to use reliably. The primary motivation for this method is converting UObject* and UClass* from
// "string" types to a distinct reference type.
bool CustomJsonSchema(
	const FProperty* Property, const FString& ParameterDefaultString, const TSharedRef<FJsonObject>& OutputSchema)
{
	RequiredModules::EnsureLoaded();

	if (UClass* Class = UAsyncFunctionResult::MatchesProperty(Property))
	{
		FJsonObject::Duplicate(UAsyncFunctionResult::GetValueJsonSchema(Class), OutputSchema);
		return true;
	}

	if (UE::ToolsetRegistry::FToolsetRegistry* Registry = UE::ToolsetRegistry::FToolsetRegistry::Get())
	{
		auto Converter = Registry->GetConverterForProperty(Property);
		if (Converter)
		{
			if (ParameterDefaultString.IsEmpty())
			{
				TSharedPtr<FJsonObject> PropertyJson = Converter->PropertyToJsonSchema(Property);
				FJsonObject::Duplicate(PropertyJson, OutputSchema);
			}
			else
			{
				// Leave "default" unset if the converter has no valid default to give.
				if (const TSharedPtr<FJsonValue> Default = Converter->PropertyToDefault(Property, ParameterDefaultString);
					Default.IsValid())
				{
					OutputSchema->SetField(TEXT("default"), Default);
				}
			}
			return true;
		}
	}

	// A struct or container without a converter of its own exports its default as tool call data does, through the
	// converters of the values it holds. The generator's own export bypasses them, so an FGuid member, for example,
	// would lose the hyphens its converter reads.
	const bool bIsAggregate = Property->IsA<FStructProperty>() || Property->IsA<FArrayProperty>() || Property->IsA<FMapProperty>() || Property->IsA<FSetProperty>();
	if (bIsAggregate && !ParameterDefaultString.IsEmpty())
	{
		// Importing an object reference looks the object up, which is fatal during a package save or the object hash
		// lock. Leave "default" unset then; the generator's own import would do the same lookup.
		TArray<const FStructProperty*> EncounteredStructProps;
		if (!UE::IsFindObjectAllowed()
			&& Property->ContainsObjectReference(EncounteredStructProps, EPropertyObjectReferenceType::Strong | EPropertyObjectReferenceType::Weak))
		{
			return true;
		}

		void* Value = FMemory::Malloc(Property->GetSize(), Property->GetMinAlignment());
		Property->InitializeValue(Value);
		ON_SCOPE_EXIT
		{
			Property->DestroyValue(Value);
			FMemory::Free(Value);
		};
		// A default the property cannot import as text, such as FVector's "1.0,2.0,3.0", is left to the generator.
		FStringOutputDevice ImportErrors;
		if (Property->ImportText_Direct(*ParameterDefaultString, Value, nullptr, PPF_None, &ImportErrors) && ImportErrors.IsEmpty())
		{
			FJsonObjectConverter::CustomExportCallback ExportCallback;
			ExportCallback.BindStatic(CustomExportSchemaDefault);
			// A struct with native text export, such as FKey, exports as a string; the schema describes it as an
			// object, so its default is left to the generator.
			if (const TSharedPtr<FJsonValue> Default = FJsonObjectConverter::UPropertyToJsonValue(
					const_cast<FProperty*>(Property), Value, CPF_None, CPF_Deprecated, &ExportCallback);
				Default.IsValid() && (!Property->IsA<FStructProperty>() || Default->Type == EJson::Object))
			{
				OutputSchema->SetField(TEXT("default"), Default);
				return true;
			}
		}
	}

	return false;
}

// The values the converters rejected during one import. A rejection does not stop the import, so
// the caller learns about every rejected value before any other failure stops it; Finish then
// fails the import.
struct FConverterRejections
{
	TArray<FText> Reasons;

	// Fails an import that had any rejection: returns false, and OutFailReason lists every
	// rejection's reason, ahead of any other failure's.
	bool Finish(bool bImported, FText* OutFailReason) const
	{
		if (Reasons.IsEmpty())
		{
			return bImported;
		}
		if (OutFailReason)
		{
			TArray<FText> AllReasons = Reasons;
			if (!bImported && !OutFailReason->IsEmpty())
			{
				AllReasons.Add(*OutFailReason);
			}
			*OutFailReason = FText::Join(FText::AsCultureInvariant(TEXT("\n")), AllReasons);
		}
		return false;
	}
};

// FJsonObjectConverter::JsonValueToUProperty for an instanced struct property during a package save or the object
// hash lock, when the default import's FindObject on _structType is fatal. Returns false to leave other imports to it.
bool JsonValueToInstancedStructSafe(
	const TSharedPtr<FJsonValue>& JsonValue, FProperty* Property, void* Value,
	UObject* Outer, EJsonObjectImportFlags ImportFlags, bool bRaiseRejections,
	TArray<FJsonImportDiagnostic>* OutDiagnostics, FConverterRejections& OutRejections)
{
	if (UE::IsFindObjectAllowed())
	{
		return false;
	}
	const FStructProperty* StructProperty = CastField<FStructProperty>(Property);
	const TSharedPtr<FJsonObject>* JsonObject = nullptr;
	FString StructTypePath;
	if (!StructProperty || StructProperty->Struct != FInstancedStruct::StaticStruct()
		|| !JsonValue->TryGetObject(JsonObject) || !(*JsonObject)->TryGetStringField(TEXT("_structType"), StructTypePath))
	{
		return false;
	}

	const auto Reject = [bRaiseRejections, &OutRejections](const FString& Reason)
	{
		if (bRaiseRejections)
		{
			UE::ToolsetRegistry::RaiseScriptError(Reason);
		}
		OutRejections.Reasons.Add(FText::AsCultureInvariant(Reason));
		return true;
	};

	// A struct asset that is not loaded, or is still loading, cannot be loaded during the save, so that is a retryable
	// error. A native struct type, named in full or by its short script package name, is always loaded, so one that does
	// not resolve is unknown.
	const FString StructTypeObjectPath = FPackageName::ExportTextPathToObjectPath(StructTypePath);
	const bool bNativeStructType = !StructTypeObjectPath.StartsWith(TEXT("/")) || StructTypeObjectPath.StartsWith(TEXT("/Script/"));
	TValueOrError<UObject*, FString> Resolved = UE::ToolsetRegistry::TryLoadSafe(StructTypePath);
	if (Resolved.HasError() && (!bNativeStructType || IsGarbageCollectingAndLockingUObjectHashTables()))
	{
		return Reject(Resolved.StealError());
	}
	UScriptStruct* FoundStruct = Resolved.HasValue() ? Cast<UScriptStruct>(Resolved.GetValue()) : nullptr;
	if (!FoundStruct)
	{
		return Reject(FString::Printf(TEXT("_structType '%s' could not be resolved for %s property %s"),
			*StructTypePath, *StructProperty->Struct->GetAuthoredName(), *Property->GetAuthoredName()));
	}

	// The default import skips its base struct check once _structType is removed.
	FInstancedStruct& InstancedStruct = *static_cast<FInstancedStruct*>(Value);
	const UScriptStruct* BaseStruct = InstancedStruct.GetScriptStruct();
#if WITH_METADATA
	BaseStruct = nullptr;
	static const FName NAME_BaseStruct("BaseStruct");
	for (const FProperty* MetadataOwner = Property; MetadataOwner; MetadataOwner = MetadataOwner->GetOwner<FProperty>())
	{
		if (const FString* BasePath = MetadataOwner->FindMetaData(NAME_BaseStruct); BasePath && !BasePath->IsEmpty())
		{
			// The base named by metadata is a native struct, only read here.
			UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
			BaseStruct = UClass::TryFindTypeSlow<UScriptStruct>(*BasePath);
			break;
		}
	}
#endif // WITH_METADATA
	if (BaseStruct && !FoundStruct->IsChildOf(BaseStruct))
	{
		return Reject(FString::Printf(TEXT("_structType '%s' is not a %s, which property %s holds"),
			*StructTypePath, *BaseStruct->GetAuthoredName(), *Property->GetAuthoredName()));
	}

	if (InstancedStruct.GetScriptStruct() != FoundStruct)
	{
		InstancedStruct.InitializeAs(FoundStruct);
	}
	const TSharedRef<FJsonObject> Fields = MakeShared<FJsonObject>();
	Fields->Values = (*JsonObject)->Values;
	Fields->RemoveField(TEXT("_structType"));
	FText FailReason;
	// Into the held struct, so the converter that led here does not run again on the property.
	if (!JsonDataToStruct(Fields, FoundStruct, InstancedStruct.GetMutableMemory(), OutDiagnostics, Outer, ImportFlags, &FailReason))
	{
		return Reject(FailReason.ToString());
	}
	return true;
}

// Customizes the default JSON data import logic to match the custom schema and data export
// logic in this file, by running the registered converter for Property, if any. Returns false
// for a value the converter does not handle, so the default import runs for it. A rejection
// returns true, so the default import does not run (for an instanced object property it would
// quietly create a default instance), and is recorded in OutRejections, which fails the import
// once it has run. bRaiseRejections raises a rejection's reason as a script error as well, for
// callers that do not ask for the failure reason.
bool CustomImport(
	const TSharedPtr<FJsonValue>& JsonValue, FProperty* Property, void* Value,
	UObject* Outer, EJsonObjectImportFlags ImportFlags, const TSet<FName>* NullableParams, bool bRaiseRejections,
	TArray<FJsonImportDiagnostic>* OutDiagnostics, FConverterRejections& OutRejections)
{
	ensureAlways(JsonValue.IsValid());
	RequiredModules::EnsureLoaded();

	if (UE::ToolsetRegistry::FToolsetRegistry* Registry = UE::ToolsetRegistry::FToolsetRegistry::Get())
	{
		auto Converter = Registry->GetConverterForProperty(Property);
		if (Converter)
		{
			TArray<FJsonImportDiagnostic> ConverterDiagnostics;
			FToolsetJsonImportContext Context;
			Context.Outer = Outer;
			Context.OutDiagnostics = &ConverterDiagnostics;
			Context.ImportFlags = ImportFlags;
			Context.NullableParams = NullableParams;
			const FToolsetJsonImportResult ImportResult = Converter->JsonDataToProperty(JsonValue, Property, Value, Context);
			if (OutDiagnostics)
			{
				for (FJsonImportDiagnostic& Diagnostic : ConverterDiagnostics)
				{
					// Converters don't receive the engine's path breadcrumb, so the segments between
					// the property prefix and this relative path may be elided; mark that honestly.
					Diagnostic.Path = Diagnostic.Path.IsEmpty()
						? FString(TEXT("(...)"))
						: FString(TEXT("(...).")) + Diagnostic.Path;
					OutDiagnostics->Add(MoveTemp(Diagnostic));
				}
			}

			switch (ImportResult.Outcome)
			{
			case EToolsetJsonImportOutcome::Imported:
				return true;
			case EToolsetJsonImportOutcome::Rejected:
				// An empty reason means the converter raised its own script error.
				if (ImportResult.Reason.IsEmpty())
				{
					OutRejections.Reasons.Add(FText::AsCultureInvariant(FString::Printf(
						TEXT("Unable to import the JSON value into property %s"), *Property->GetAuthoredName())));
				}
				else
				{
					if (bRaiseRejections)
					{
						UE::ToolsetRegistry::RaiseScriptError(ImportResult.Reason);
					}
					OutRejections.Reasons.Add(FText::AsCultureInvariant(ImportResult.Reason));
				}
				return true;
			case EToolsetJsonImportOutcome::Unhandled:
				break;
			}
		}
	}

	// After any registered converter, which receives the instanced struct's JSON unchanged, _structType included.
	return JsonValueToInstancedStructSafe(JsonValue, Property, Value, Outer, ImportFlags, bRaiseRejections, OutDiagnostics, OutRejections);
}

// The import callback shared by JsonDataToProperty and JsonDataToStruct; it records rejections in
// OutRejections, which must outlive the import.
FJsonObjectConverter::CustomImportCallback MakeImportCallback(
	UObject* Outer, EJsonObjectImportFlags ImportFlags, const TSet<FName>* NullableParams, bool bRaiseRejections,
	TArray<FJsonImportDiagnostic>* OutDiagnostics, FConverterRejections& OutRejections)
{
	FJsonObjectConverter::CustomImportCallback ImportCallback;
	// TODO: this will always pass our Outer as the Outer for the CustomImport, even when technically
	// this should switch to an instanced subobject when recursing inside objects.
	// This would require updating the actual FJsonObjectConverter::CustomImportCallback to have the
	// current Outer as a parameter, which it could populate as it recurses.
	ImportCallback.BindLambda(
		[Outer, ImportFlags, NullableParams, bRaiseRejections, OutDiagnostics, &OutRejections](
			const TSharedPtr<FJsonValue>& JsonValue, FProperty* Property, void* Value)
		{
			return CustomImport(
				JsonValue, Property, Value, Outer, ImportFlags, NullableParams, bRaiseRejections, OutDiagnostics, OutRejections);
		});
	return ImportCallback;
}

// This method customizes the default JSON data export behavior to align with the
// custom schema generated by CustomJsonSchema().
TSharedPtr<FJsonValue> CustomExport(FProperty* Property, const void* Value)
{
	RequiredModules::EnsureLoaded();

	if (auto Result = PropertyValueAsObject<UAsyncFunctionResult>(Property, Value);
		Result.IsSet())
	{
		return *Result ? (*Result)->GetValueAsJson() : nullptr;
	}

	if (UE::ToolsetRegistry::FToolsetRegistry* Registry = UE::ToolsetRegistry::FToolsetRegistry::Get())
	{
		auto Converter = Registry->GetConverterForProperty(Property);
		if (Converter)
		{
			return Converter->PropertyToJsonData(Property, Value);
		}
	}
	
	return nullptr;
}

bool HasCustomImporter(TNotNull<const FProperty*> Property)
{
	RequiredModules::EnsureLoaded();
	UE::ToolsetRegistry::FToolsetRegistry* Registry = UE::ToolsetRegistry::FToolsetRegistry::Get();
	return Registry != nullptr &&
		Registry->GetConverterForProperty(Property) != nullptr;
}

TSharedPtr<FJsonObject> PropertyToJsonSchema(TNotNull<const FProperty*> Property)
{
	RequiredModules::EnsureLoaded();
	FJsonSchemaPropertyFilter::CustomCallback CustomCallback;
	CustomCallback.BindStatic(CustomJsonSchema);
	FJsonSchemaPropertyFilter PropertyFilter;
	PropertyFilter.CustomCb = &CustomCallback;
	PropertyFilter.ImportFlags = EJsonObjectImportFlags::StrictForImmutableStructs;
	return FJsonSchemaGenerator::FPropertyToJsonSchemaObject(Property, PropertyFilter);
}

TSharedPtr<FJsonValue> PropertyToJsonData(
	TNotNull<FProperty*> Property, TNotNull<const void*> Value, const TSharedPtr<FJsonObject>& Schema)
{
	RequiredModules::EnsureLoaded();
	FJsonObjectConverter::CustomExportCallback CustomExportCallback;
	CustomExportCallback.BindStatic(CustomExport);
	// Skip only deprecated properties, as the schema does. With no skip flags, FJsonObjectConverter
	// also skips transient ones, which the schema declares and import accepts.
	const EPropertyFlags SkipFlags = CPF_Deprecated;
	return RestoreSchemaKeyCase(
		FJsonObjectConverter::UPropertyToJsonValue(Property, Value, CPF_None, SkipFlags, &CustomExportCallback), Schema);
}

bool JsonDataToProperty(
	const TSharedPtr<FJsonValue>& JsonValue, TNotNull<FProperty*> Property, TNotNull<void*> OutValue,
	UObject* Outer, TArray<FJsonImportDiagnostic>* OutDiagnostics, EJsonObjectImportFlags ImportFlags, FText* OutFailReason)
{
	RequiredModules::EnsureLoaded();
	// FJsonObjectConverter logs a generic "Unable to import" error on LogJson when any property
	// fails to convert. The caller gets the specific reason, through OutFailReason or a script
	// error, so the generic log noise just clutters output.
	LOG_SCOPE_VERBOSITY_OVERRIDE(LogJson, ELogVerbosity::Fatal);
	FConverterRejections Rejections;
	const FJsonObjectConverter::CustomImportCallback ImportCallback = MakeImportCallback(
		Outer, ImportFlags, /*NullableParams=*/nullptr, OutFailReason == nullptr, OutDiagnostics, Rejections);
	const bool bImported = FJsonObjectConverter::JsonValueToUProperty(
		JsonValue, Property, OutValue, 0, 0, false, OutFailReason, &ImportCallback, OutDiagnostics, ImportFlags);
	return Rejections.Finish(bImported, OutFailReason);
}

TSharedPtr<FJsonObject> StructToJsonSchema(
	TNotNull<const UStruct*> StructDefinition, bool UserVisiblePropertiesOnly,
	const TSet<FString>& InSkipAuthoredNames, const void* InstanceMemory)
{
	RequiredModules::EnsureLoaded();
	FJsonSchemaPropertyFilter::CustomCallback CustomCallback;
	CustomCallback.BindStatic(CustomJsonSchema);
	FJsonSchemaPropertyFilter PropertyFilter;
	PropertyFilter.CustomCb = &CustomCallback;
	PropertyFilter.ImportFlags = EJsonObjectImportFlags::StrictForImmutableStructs;
	PropertyFilter.CheckFlags = GetCheckFlags(UserVisiblePropertiesOnly);
	PropertyFilter.SkipFlags = CPF_Deprecated;
	PropertyFilter.SkipPropertyMemberPaths = InSkipAuthoredNames;
	TSharedPtr<FJsonObject> Schema = FJsonSchemaGenerator::UStructToJsonSchemaObject(StructDefinition, PropertyFilter, nullptr, InstanceMemory);
	const TSharedPtr<FJsonObject>* Properties = nullptr;
	if (InstanceMemory && Schema && Schema->TryGetObjectField(TEXT("properties"), Properties))
	{
		// InstanceMemory resolves dynamic types in the generator, but its defaults still come from the type.
		for (FProperty* Property : TFieldRange<FProperty>(StructDefinition))
		{
			const FString JsonKey = PropertyFilter.PropertyAuthoredNameToJsonKey(Property->GetAuthoredName());
			const TSharedPtr<FJsonObject>* PropertySchema = nullptr;
			if ((*Properties)->TryGetObjectField(JsonKey, PropertySchema))
			{
				const TSharedPtr<FJsonValue> InstanceValue = PropertyToJsonData(Property, Property->ContainerPtrToValuePtr<void>(InstanceMemory), *PropertySchema);
				// A converter may share its JSON value; filtering only changes this schema's copy.
				SetInstanceDefaults(PropertySchema->ToSharedRef(), InstanceValue ? FJsonValue::Duplicate(InstanceValue) : nullptr);
			}
		}
	}

	return Schema;
}

TSharedPtr<FJsonObject> StructToJsonData(
	TNotNull<const UStruct*> StructDefinition, TNotNull<const void*> Struct, bool UserVisiblePropertiesOnly)
{
	RequiredModules::EnsureLoaded();
	FJsonObjectConverter::CustomExportCallback CustomExportCallback;
	CustomExportCallback.BindStatic(CustomExport);
	TSharedPtr<FJsonObject> JsonObject = MakeShared<FJsonObject>();
	EPropertyFlags CheckFlags = GetCheckFlags(UserVisiblePropertiesOnly);
	EPropertyFlags SkipFlags = CPF_Deprecated;
	if (FJsonObjectConverter::UStructToJsonObject(
		StructDefinition, Struct, JsonObject.ToSharedRef(), CheckFlags, SkipFlags, &CustomExportCallback))
	{
		return JsonObject;
	}
	return nullptr;
}

bool JsonDataToStruct(
	const TSharedRef<FJsonObject>& JsonObject, TNotNull<const UStruct*> StructDefinition, TNotNull<void*> OutStruct,
	TArray<FJsonImportDiagnostic>* OutDiagnostics, UObject* Outer, EJsonObjectImportFlags ImportFlags, FText* OutFailReason,
	const TSet<FName>* NullableParams)
{
	RequiredModules::EnsureLoaded();
	// See note in JsonDataToProperty.
	LOG_SCOPE_VERBOSITY_OVERRIDE(LogJson, ELogVerbosity::Fatal);
	FConverterRejections Rejections;
	const FJsonObjectConverter::CustomImportCallback ImportCallback = MakeImportCallback(
		Outer, ImportFlags, NullableParams, OutFailReason == nullptr, OutDiagnostics, Rejections);
	const bool bImported = FJsonObjectConverter::JsonObjectToUStruct(
		JsonObject, StructDefinition, OutStruct, 0, 0, false, OutFailReason, &ImportCallback, OutDiagnostics, ImportFlags);
	return Rejections.Finish(bImported, OutFailReason);
}

}  // namespace UE::ToolsetRegistry::Internal::ToolsetJson
