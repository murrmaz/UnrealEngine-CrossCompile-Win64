// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DataTableToolset.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetScriptingUtils.h"
#include "AsyncFunctionResult/AsyncFunctionResultUtils.h"
#include "DataTableEditorUtils.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "EditorToolsetHelpers.h"
#include "Engine/DataTable.h"
#include "Factories/CSVImportFactory.h"
#include "Factories/DataTableFactory.h"
#include "Kismet/DataTableFunctionLibrary.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "ScopedTransaction.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "StructUtils/InstancedStruct.h"
#include "StructUtils/UserDefinedStruct.h"
#include "ToolsetRegistry/AssetHelpers.h"
#include "ToolsetRegistry/ToolsetLibrary.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "UObject/Package.h"

namespace
{
	// Reads SourceFile into a throwaway table as the import would, and returns the reader's
	// problems if it yields no rows, or empty if the file is usable. The import empties an
	// existing table before reading the file, so an unreadable file would leave it empty (and a
	// new table would be created empty). Returns empty for a missing or non-.csv file, leaving
	// those errors to the import.
	FString FindUnreadableCsvProblems(const FString& SourceFile, UScriptStruct* Schema, UDataTable* Existing)
	{
		FString Csv;
		if (!FPaths::GetExtension(SourceFile).Equals(TEXT("csv"), ESearchCase::IgnoreCase)
			|| !FFileHelper::LoadFileToString(Csv, *SourceFile))
		{
			return FString();
		}

		UDataTable* Probe = NewObject<UDataTable>(GetTransientPackage());
		if (Existing)
		{
			Probe->CopyImportOptions(Existing);
		}
		Probe->RowStruct = Schema;
		const TArray<FString> Problems = Probe->CreateTableFromCSVString(Csv);
		if (Problems.IsEmpty() || Probe->GetRowMap().Num() > 0)
		{
			return FString();
		}
		return FString::Join(Problems, TEXT(" "));
	}

	// Returns the table's row struct, or null after raising an error if it has none.
	const UScriptStruct* RequireRowStruct(const UDataTable* DataTable)
	{
		const UScriptStruct* RowStruct = DataTable->GetRowStruct();
		if (!RowStruct)
		{
			UKismetSystemLibrary::RaiseScriptError(
				FString::Printf(TEXT("%s has no row struct."), *DataTable->GetName()));
		}
		return RowStruct;
	}
}

TArray<FSoftObjectPath> UDataTableToolset::SearchRowStructs(const FString& StructName)
{
	TArray<FSoftObjectPath> Matches;
	for (UScriptStruct* Struct : UToolsetLibrary::GetDerivedStructs(FTableRowBase::StaticStruct()))
	{
		if (Struct && Struct->GetName().MatchesWildcard(StructName))
		{
			Matches.Add(FSoftObjectPath(Struct));
		}
	}

	// search_sub_classes matches native UserDefinedStruct subclasses too, mirroring the
	// engine's own IsA<UUserDefinedStruct>() check. This finds struct assets by path without
	// loading them, unlike GetDerivedStructs (which only sees already-loaded structs).
	FAssetRegistryModule& AssetRegistryModule =
		FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	TArray<FAssetData> UserStructAssets;
	if (UE::EditorToolset::RefuseWhileObjectHashLocked(TEXT("Row structs"), TEXT("searched")))
	{
		return TArray<FSoftObjectPath>();
	}
	{
		UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
		AssetRegistryModule.Get().GetAssetsByClass(
			UUserDefinedStruct::StaticClass()->GetClassPathName(), UserStructAssets, /*bSearchSubClasses=*/true);
	}
	for (const FAssetData& AssetData : UserStructAssets)
	{
		if (AssetData.AssetName.ToString().MatchesWildcard(StructName))
		{
			Matches.Add(FSoftObjectPath(
				FString::Printf(TEXT("%s.%s"), *AssetData.PackageName.ToString(), *AssetData.AssetName.ToString())));
		}
	}
	return Matches;
}

UAsyncImportResult* UDataTableToolset::ImportFile(
	const FString& FolderPath, const FString& AssetName, const FString& SourceFile, UScriptStruct* Schema,
	bool bReplaceExisting, bool bSave)
{
	using namespace UE::AsyncFunctionResult;

	// An automated import uses Schema even when replacing, so a different schema would silently
	// change the struct under everything that references the table.
	UDataTable* Existing = nullptr;
	if (bReplaceExisting)
	{
		const FString AssetPath = UToolsetLibrary::ResolveAssetPath(FolderPath) / AssetName;
		Existing = AssetScriptingUtils::LoadAccessibleObject<UDataTable>(FSoftObjectPath(AssetPath + TEXT(".") + AssetName));
		if (Existing && Existing->RowStruct != Schema)
		{
			return MakeErrorResult<UAsyncImportResult>(FString::Printf(
				TEXT("Cannot replace %s at %s: it uses schema %s, not %s. Pass the existing schema, or import under a new name."),
				*AssetName, *FolderPath, *GetNameSafe(Existing->RowStruct), *GetNameSafe(Schema)));
		}
	}

	const FString Problems = FindUnreadableCsvProblems(SourceFile, Schema, Existing);
	if (!Problems.IsEmpty())
	{
		return MakeErrorResult<UAsyncImportResult>(FString::Printf(
			TEXT("Cannot import %s as a DataTable: %s"), *SourceFile, *Problems));
	}

	UCSVImportFactory* Factory = NewObject<UCSVImportFactory>();
	Factory->AutomatedImportSettings.ImportType = ECSVImportType::ECSV_DataTable;
	Factory->AutomatedImportSettings.ImportRowStruct = Schema;
	return UE::ToolsetRegistry::ImportAsset(FolderPath, AssetName, SourceFile, Factory, /*Options=*/nullptr,
		bReplaceExisting, bSave, UDataTable::StaticClass());
}

UDataTable* UDataTableToolset::Create(
	const FString& FolderPath, const FString& AssetName, UScriptStruct* Schema)
{
	UDataTableFactory* Factory = NewObject<UDataTableFactory>();
	Factory->Struct = Schema;
	return Cast<UDataTable>(
		UE::ToolsetRegistry::CreateAsset(FolderPath, AssetName, UDataTable::StaticClass(), Factory));
}

FString UDataTableToolset::GetSchema(UDataTable* DataTable)
{
	if (!DataTable)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("DataTable must not be null."));
		return FString();
	}
	// DataTable row structs expose all fields as columns regardless of Blueprint visibility, so
	// pass false to include properties that may lack CPF_BlueprintVisible.
	return UToolsetLibrary::ListStructProperties(DataTable->GetRowStruct(), false);
}

TArray<FString> UDataTableToolset::ListRows(UDataTable* DataTable)
{
	if (!DataTable)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("DataTable must not be null."));
		return {};
	}
	TArray<FString> Result;
	Result.Reserve(DataTable->GetRowMap().Num());
	for (const FName& RowName : DataTable->GetRowNames())
	{
		Result.Add(RowName.ToString());
	}
	return Result;
}

void UDataTableToolset::AddRows(UDataTable* DataTable, const TArray<FString>& RowNames)
{
	if (!DataTable)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("DataTable must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(DataTable))
	{
		return;
	}
	if (!RequireNoDuplicateNames(RowNames, TEXT("add")) || !RequireRowsDontExist(DataTable, RowNames))
	{
		return;
	}
	const UScriptStruct* RowStruct = RequireRowStruct(DataTable);
	if (!RowStruct)
	{
		return;
	}
	const FScopedTransaction Transaction(NSLOCTEXT("DataTableToolset", "AddRows", "Add Data Table Rows"));
	DataTable->Modify();
	for (const FString& RowName : RowNames)
	{
		// A new row holds the struct's defaults.
		const FStructOnScope NewRow(RowStruct);
		DataTable->AddRow(FName(*RowName), NewRow.GetStructMemory(), RowStruct);
	}
	DataTable->MarkPackageDirty();
	// Rows that derive values from other rows are refreshed, as the import this replaced did.
	DataTable->HandleDataTableChanged();
}

void UDataTableToolset::RemoveRows(UDataTable* DataTable, const TArray<FString>& RowNames)
{
	if (!DataTable)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("DataTable must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(DataTable))
	{
		return;
	}
	if (!RequireNoDuplicateNames(RowNames, TEXT("remove")) || !RequireRowsExist(DataTable, RowNames))
	{
		return;
	}
	const FScopedTransaction Transaction(NSLOCTEXT("DataTableToolset", "RemoveRows", "Remove Data Table Rows"));
	DataTable->Modify();
	for (const FString& RowName : RowNames)
	{
		const FName RowFName(*RowName);
		UDataTableFunctionLibrary::RemoveDataTableRow(DataTable, RowFName);
		if (UDataTableFunctionLibrary::DoesDataTableRowExist(DataTable, RowFName))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("Error removing row '%s' from data table."), *RowName));
			return;
		}
	}
}

void UDataTableToolset::RenameRows(UDataTable* DataTable, const TMap<FString, FString>& Renames)
{
	if (!DataTable)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("DataTable must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(DataTable))
	{
		return;
	}
	// Only a different, non-empty target moves a row. An explicit empty-string target name means "no rename,"
	// not "rename to empty string," so a row it leaves in place still holds its name.
	TMap<FString, FString> Effective;
	for (const TPair<FString, FString>& Rename : Renames)
	{
		if (!Rename.Value.IsEmpty() && !Rename.Value.Equals(Rename.Key, ESearchCase::CaseSensitive))
		{
			Effective.Add(Rename.Key, Rename.Value);
		}
	}
	TArray<FString> OldNames;
	TArray<FString> NewNames;
	Renames.GetKeys(OldNames);
	Effective.GenerateValueArray(NewNames);
	if (!RequireNoDuplicateNames(NewNames, TEXT("rename to")) || !RequireRowsExist(DataTable, OldNames))
	{
		return;
	}
	TArray<FString> Conflicts;
	for (const FString& NewName : NewNames)
	{
		if (!Effective.Contains(NewName)
			&& UDataTableFunctionLibrary::DoesDataTableRowExist(DataTable, FName(*NewName)))
		{
			Conflicts.AddUnique(NewName);
		}
	}
	if (!Conflicts.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("New row names already exist in the data table: %s."),
			*FString::Join(Conflicts, TEXT(", "))));
		return;
	}

	TArray<TPair<FName, FName>> Moves;
	for (const FName& OldName : DataTable->GetRowNames())
	{
		if (const FString* Target = Effective.Find(OldName.ToString()))
		{
			Moves.Emplace(OldName, FName(**Target));
		}
	}
	if (Moves.IsEmpty())
	{
		return;
	}

	// Each row moves through a temporary name, so swapped names and chains don't collide. The row
	// keeps its place in the table and its data is never copied.
	const FScopedTransaction Transaction(NSLOCTEXT("DataTableToolset", "RenameRows", "Rename Data Table Rows"));
	const FGuid Unique = FGuid::NewGuid();
	TArray<FName> Temporaries;
	for (int32 Index = 0; Index < Moves.Num(); ++Index)
	{
		Temporaries.Add(FName(*FString::Printf(TEXT("%s_%d"), *Unique.ToString(), Index)));
		if (!FDataTableEditorUtils::RenameRow(DataTable, Moves[Index].Key, Temporaries[Index]))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("Error renaming row '%s' in data table."), *Moves[Index].Key.ToString()));
			return;
		}
	}
	for (int32 Index = 0; Index < Moves.Num(); ++Index)
	{
		if (!FDataTableEditorUtils::RenameRow(DataTable, Temporaries[Index], Moves[Index].Value))
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("Error renaming row '%s' to '%s' in data table."),
				*Moves[Index].Key.ToString(), *Moves[Index].Value.ToString()));
			return;
		}
	}
	DataTable->MarkPackageDirty();
	// Rows that derive values from other rows' names are refreshed, as the import this replaced did.
	DataTable->HandleDataTableChanged();
}

FString UDataTableToolset::GetRows(UDataTable* DataTable, const TArray<FString>& RowNames)
{
	if (!DataTable)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("DataTable must not be null."));
		return FString();
	}
	if (!RequireRowsExist(DataTable, RowNames))
	{
		return FString();
	}
	// Build a case-insensitive map from lowercased key to schema-canonical key so the returned
	// keys always match what GetSchema reports. Deprecated columns are excluded from the schema
	// and are omitted from the result to keep the two consistent.
	const TMap<FString, FString> LowerToSchema = GetSchemaLowerToKey(DataTable);
	const TSet<FString> Requested(RowNames);

	const TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
	for (const FName& RowName : DataTable->GetRowNames())
	{
		if (!Requested.Contains(RowName.ToString()))
		{
			continue;
		}
		const TSharedPtr<FJsonObject> RowResult = RowToJson(DataTable, RowName, LowerToSchema);
		if (!RowResult.IsValid())
		{
			return FString();
		}
		Result->SetObjectField(RowName.ToString(), RowResult);
	}

	FString OutJson;
	const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&OutJson);
	FJsonSerializer::Serialize(
		TSharedPtr<FJsonValue>(MakeShared<FJsonValueObject>(Result)), FString(), Writer);
	return OutJson;
}

void UDataTableToolset::SetRows(UDataTable* DataTable, const FString& Values)
{
	if (!DataTable)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("DataTable must not be null."));
		return;
	}
	if (!UE::EditorToolset::RequireEditable(DataTable))
	{
		return;
	}

	TSharedPtr<FJsonObject> RowsData;
	{
		const TSharedRef<TJsonReader<TCHAR>> Reader = TJsonReaderFactory<TCHAR>::Create(Values);
		if (!FJsonSerializer::Deserialize(Reader, RowsData) || !RowsData.IsValid())
		{
			UKismetSystemLibrary::RaiseScriptError(TEXT("values must be a JSON object."));
			return;
		}
	}
	for (const TPair<FString, TSharedPtr<FJsonValue>> Pair : RowsData->Values)
	{
		if (!Pair.Value.IsValid() || Pair.Value->Type != EJson::Object)
		{
			UKismetSystemLibrary::RaiseScriptError(
				FString::Printf(TEXT("Values for row '%s' must be a JSON object."), *Pair.Key));
			return;
		}
	}

	TArray<FString> RequestedNames;
	for (const auto& Pair : RowsData->Values)
	{
		RequestedNames.Add(FString(Pair.Key.ToView()));
	}
	if (!RequireRowsExist(DataTable, RequestedNames))
	{
		return;
	}

	// Validate user-supplied keys against the schema. Deprecated columns are excluded from the
	// schema and cannot be set. Case-insensitive to match GetSchema behaviour.
	const TMap<FString, FString> ValidLower = GetSchemaLowerToKey(DataTable);
	for (const TPair<FString, TSharedPtr<FJsonValue>> Pair : RowsData->Values)
	{
		TArray<FString> Invalid;
		for (const TPair<FString, TSharedPtr<FJsonValue>> KeyValue : Pair.Value->AsObject()->Values)
		{
			if (!ValidLower.Contains(KeyValue.Key.ToLower()))
			{
				Invalid.Add(KeyValue.Key);
			}
		}
		if (!Invalid.IsEmpty())
		{
			UKismetSystemLibrary::RaiseScriptError(FString::Printf(
				TEXT("Properties not found in schema: %s"), *FString::Join(Invalid, TEXT(", "))));
			return;
		}
	}

	const UScriptStruct* RowStruct = RequireRowStruct(DataTable);
	if (!RowStruct)
	{
		return;
	}

	// Edit a copy of each row so a refused value leaves the table untouched, and write nothing
	// until every row has been set. The copy shares the row's instanced subobjects, which an inline value
	// edits in place, so a refusal after such an edit leaves that subobject changed.
	TArray<TPair<FName, TSharedPtr<FStructOnScope>>> Edited;
	for (const TPair<FString, TSharedPtr<FJsonValue>> Pair : RowsData->Values)
	{
		const FName RowName(*Pair.Key);
		const TSharedRef<FJsonObject> Properties = MakeShared<FJsonObject>();
		for (const TPair<FString, TSharedPtr<FJsonValue>> KeyValue : Pair.Value->AsObject()->Values)
		{
			Properties->SetField(ValidLower.FindChecked(KeyValue.Key.ToLower()), KeyValue.Value);
		}
		FString PropertiesJson;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&PropertiesJson);
		FJsonSerializer::Serialize(Properties, Writer);

		const TSharedPtr<FStructOnScope> Row = MakeShared<FStructOnScope>(RowStruct);
		RowStruct->CopyScriptStruct(Row->GetStructMemory(), DataTable->FindRowUnchecked(RowName));
		if (!UToolsetLibrary::SetStructProperties(RowStruct, Row->GetStructMemory(), PropertiesJson, DataTable))
		{
			return;
		}
		// The import this replaced gave the row its post-import fix-up, which derives values from the columns just
		// set. It must come before the write, as the table's change callback may derive them the other way.
		if (RowStruct->IsChildOf(FTableRowBase::StaticStruct()))
		{
			TArray<FString> Problems;
			reinterpret_cast<FTableRowBase*>(Row->GetStructMemory())->OnPostDataImport(DataTable, RowName, Problems);
			if (!Problems.IsEmpty())
			{
				UKismetSystemLibrary::RaiseScriptError(FString::Printf(
					TEXT("Row '%s' could not be set: %s"), *Pair.Key, *FString::Join(Problems, TEXT(" "))));
				return;
			}
		}
		Edited.Emplace(RowName, Row);
	}

	const FScopedTransaction Transaction(NSLOCTEXT("DataTableToolset", "SetRows", "Set Data Table Rows"));
	DataTable->Modify();
	for (const TPair<FName, TSharedPtr<FStructOnScope>>& Row : Edited)
	{
		// Written over the row where it is: AddRow would remove it and add it again at the end of the table.
		RowStruct->CopyScriptStruct(DataTable->FindRowUnchecked(Row.Key), Row.Value->GetStructMemory());
	}
	DataTable->MarkPackageDirty();
	// Rows that derive values from other rows are refreshed, as the import this replaced did.
	DataTable->HandleDataTableChanged();
}

FString UDataTableToolset::Diff(const FString& OldAssetPath, const FString& NewAssetPath)
{
	return UE::ToolsetRegistry::DiffAssets<UDataTable>(
		OldAssetPath, NewAssetPath, &UDataTableToolset::Canonicalize);
}

bool UDataTableToolset::RequireNoDuplicateNames(const TArray<FString>& RowNames, const FString& Action)
{
	TSet<FString> Seen;
	TArray<FString> Duplicates;
	for (const FString& Name : RowNames)
	{
		bool bAlreadyInSet = false;
		Seen.Add(Name, &bAlreadyInSet);
		if (bAlreadyInSet)
		{
			Duplicates.AddUnique(Name);
		}
	}
	if (Duplicates.IsEmpty())
	{
		return true;
	}
	UKismetSystemLibrary::RaiseScriptError(FString::Printf(
		TEXT("Cannot %s rows with the same name: %s."), *Action, *FString::Join(Duplicates, TEXT(", "))));
	return false;
}

bool UDataTableToolset::RequireRowsExist(UDataTable* DataTable, const TArray<FString>& RowNames)
{
	TArray<FString> Missing;
	for (const FString& Name : RowNames)
	{
		if (!UDataTableFunctionLibrary::DoesDataTableRowExist(DataTable, FName(*Name)))
		{
			Missing.Add(Name);
		}
	}
	if (Missing.IsEmpty())
	{
		return true;
	}
	UKismetSystemLibrary::RaiseScriptError(FString::Printf(
		TEXT("Rows do not exist in the data table: %s."), *FString::Join(Missing, TEXT(", "))));
	return false;
}

bool UDataTableToolset::RequireRowsDontExist(UDataTable* DataTable, const TArray<FString>& RowNames)
{
	TArray<FString> Existing;
	for (const FString& Name : RowNames)
	{
		if (UDataTableFunctionLibrary::DoesDataTableRowExist(DataTable, FName(*Name)))
		{
			Existing.Add(Name);
		}
	}
	if (Existing.IsEmpty())
	{
		return true;
	}
	UKismetSystemLibrary::RaiseScriptError(FString::Printf(
		TEXT("Rows already exist in the data table: %s."), *FString::Join(Existing, TEXT(", "))));
	return false;
}

TMap<FString, FString> UDataTableToolset::GetSchemaLowerToKey(UDataTable* DataTable)
{
	TMap<FString, FString> Result;
	const FString SchemaJson = GetSchema(DataTable);
	TSharedPtr<FJsonObject> Schema;
	const TSharedRef<TJsonReader<TCHAR>> Reader = TJsonReaderFactory<TCHAR>::Create(SchemaJson);
	if (FJsonSerializer::Deserialize(Reader, Schema) && Schema.IsValid())
	{
		for (const auto& Pair : Schema->Values)
		{
			const FString Key(Pair.Key.ToView());
			Result.Add(Key.ToLower(), Key);
		}
	}
	return Result;
}

TSharedPtr<FJsonObject> UDataTableToolset::RowToJson(
	UDataTable* DataTable, FName RowName, const TMap<FString, FString>& SchemaLowerToKey)
{
	const UScriptStruct* RowStruct = RequireRowStruct(DataTable);
	if (!RowStruct)
	{
		return nullptr;
	}
	const FString RowJson = UToolsetLibrary::GetStructProperties(RowStruct, DataTable->FindRowUnchecked(RowName));
	if (RowJson.IsEmpty())
	{
		return nullptr;
	}

	TSharedPtr<FJsonObject> Members;
	const TSharedRef<TJsonReader<TCHAR>> Reader = TJsonReaderFactory<TCHAR>::Create(RowJson);
	if (!FJsonSerializer::Deserialize(Reader, Members) || !Members.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Row '%s' of %s cannot be read."), *RowName.ToString(), *DataTable->GetName()));
		return nullptr;
	}

	// Only the schema's columns are returned, under the schema's spelling, so deprecated members
	// are omitted and the keys match GetSchema.
	const TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
	for (const TPair<FString, TSharedPtr<FJsonValue>> Pair : Members->Values)
	{
		if (const FString* SchemaKey = SchemaLowerToKey.Find(Pair.Key.ToLower()))
		{
			Result->SetField(*SchemaKey, Pair.Value);
		}
	}
	return Result;
}

TSharedPtr<FJsonValue> UDataTableToolset::Canonicalize(UDataTable* DataTable)
{
	const TMap<FString, FString> LowerToSchema = GetSchemaLowerToKey(DataTable);
	const TSharedRef<FJsonObject> Rows = MakeShared<FJsonObject>();
	for (const FName& RowName : DataTable->GetRowNames())
	{
		if (const TSharedPtr<FJsonObject> Row = RowToJson(DataTable, RowName, LowerToSchema))
		{
			Rows->SetObjectField(RowName.ToString(), Row.ToSharedRef());
		}
	}

	const TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	const UScriptStruct* Schema = DataTable->GetRowStruct();
	Root->SetStringField(TEXT("schema"), Schema ? Schema->GetName() : FString());
	Root->SetObjectField(TEXT("rows"), Rows);
	return MakeShared<FJsonValueObject>(Root);
}
