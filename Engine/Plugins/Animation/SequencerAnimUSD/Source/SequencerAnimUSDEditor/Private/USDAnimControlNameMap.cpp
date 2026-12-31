// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimControlNameMap.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Policies/PrettyJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "USDAnimTypes.h"

namespace UE::SequencerAnimUSD
{
	namespace ControlNameMapPrivate
	{
		const TCHAR* const TypeName = TEXT("SequencerAnimUSDControlNameMap");
		constexpr int32 Version = 1;
	}

	bool ParseControlNameMap(const FString& JsonText, const FString& SourceName, TMap<FName, FName>& OutMap, FUSDAnimMessages& OutMessages)
	{
		using namespace ControlNameMapPrivate;

		TSharedPtr<FJsonObject> Root;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<TCHAR>::Create(JsonText), Root) || !Root.IsValid())
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("'%s' isn't JSON"), *SourceName));
			return false;
		}
		FString Type;
		if (Root->TryGetStringField(TEXT("type"), Type) && Type != TypeName)
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("'%s' isn't a control name map (type '%s')"), *SourceName, *Type));
			return false;
		}
		int32 FileVersion = 0;
		if (Root->TryGetNumberField(TEXT("version"), FileVersion) && FileVersion > Version)
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("'%s' has version %d, newer than this editor reads (%d)"), *SourceName, FileVersion, Version));
			return false;
		}
		const TSharedPtr<FJsonObject>* MapObject = nullptr;
		if (!Root->TryGetObjectField(TEXT("map"), MapObject) || !MapObject || !MapObject->IsValid())
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("'%s' has no \"map\" object"), *SourceName));
			return false;
		}

		TMap<FName, FName> Map;
		for (const TPair<FJsonObject::FStringType, TSharedPtr<FJsonValue>>& Entry : (*MapObject)->Values)
		{
			const FString Key(*Entry.Key);
			const FString Value = Entry.Value.IsValid() && Entry.Value->Type == EJson::String ? Entry.Value->AsString() : FString();
			if (Key.IsEmpty() || Value.IsEmpty())
			{
				OutMessages.Warnings.Add(FString::Printf(TEXT("Control name map entry '%s' is skipped: its value isn't a control name"), *Key));
				continue;
			}
			if (Key.Len() >= NAME_SIZE || Value.Len() >= NAME_SIZE)
			{
				OutMessages.Warnings.Add(FString::Printf(TEXT("Control name map entry '%s' is skipped: a name is %d characters or longer"), *Key.Left(64), NAME_SIZE));
				continue;
			}
			Map.Add(FName(*Key), FName(*Value));
		}
		OutMap = MoveTemp(Map);
		return true;
	}

	FString MakeControlNameMapJson(const TMap<FName, FName>& Map)
	{
		using namespace ControlNameMapPrivate;

		TArray<TPair<FString, FString>> Entries;
		for (const TPair<FName, FName>& Entry : Map)
		{
			Entries.Emplace(Entry.Key.ToString(), Entry.Value.ToString());
		}
		Entries.Sort([](const TPair<FString, FString>& First, const TPair<FString, FString>& Second)
		{
			return First.Key < Second.Key;
		});

		FString Text;
		const TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer = TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&Text);
		Writer->WriteObjectStart();
		Writer->WriteValue(TEXT("type"), FString(TypeName));
		Writer->WriteValue(TEXT("version"), Version);
		Writer->WriteObjectStart(TEXT("map"));
		for (const TPair<FString, FString>& Entry : Entries)
		{
			Writer->WriteValue(Entry.Key, Entry.Value);
		}
		Writer->WriteObjectEnd();
		Writer->WriteObjectEnd();
		Writer->Close();
		return Text;
	}

	bool ReadControlNameMap(const FString& FilePath, TMap<FName, FName>& OutMap, FUSDAnimMessages& OutMessages)
	{
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *FilePath))
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("Couldn't read '%s'"), *FilePath));
			return false;
		}
		return ParseControlNameMap(Text, FPaths::GetCleanFilename(FilePath), OutMap, OutMessages);
	}

	bool WriteControlNameMap(const FString& FilePath, const TMap<FName, FName>& Map, FUSDAnimMessages& OutMessages)
	{
		if (!FFileHelper::SaveStringToFile(MakeControlNameMapJson(Map), *FilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			OutMessages.Errors.Add(FString::Printf(TEXT("Couldn't write '%s'"), *FilePath));
			return false;
		}
		return true;
	}
}
