// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ToolsetRegistry/ToolsetJsonConverter.h"
#include "ToolsetRegistry/ToolsetReference.h"

namespace UE::ToolsetRegistry
{
	/// Converts UObject and UClass references.
	class FToolsetReferenceConverter : public FToolsetJsonConverter
	{
	public:
		virtual FString GetName() const  override;

		virtual bool CanConvertProperty(TNotNull<const FProperty*> Property)  override;

		virtual TSharedPtr<FJsonObject> PropertyToJsonSchema(
			TNotNull<const FProperty*> Property)  override;

		virtual TSharedPtr<FJsonValue> PropertyToDefault(
			TNotNull<const FProperty*> Property, const FString& DefaultString)  override;

		virtual TSharedPtr<FJsonValue> PropertyToJsonData(
			TNotNull<FProperty*> Property, const void* Value)  override;

		virtual FToolsetJsonImportResult JsonDataToProperty(
			const TSharedPtr<FJsonValue>& JsonValue, TNotNull<FProperty*> Property,
			void* OutValue, const FToolsetJsonImportContext& Context)  override;

		/// Whether DefaultString, the default value of a parameter as its function declares it, is a null
		/// reference: empty, "None" or "null" for a parameter of any type, and for an FSoftObjectPath or
		/// FSoftClassPath parameter any text its own import reads as a null path, so that no spelling of
		/// one is assumed.
		static bool IsNullReferenceDefault(TNotNull<const FProperty*> Property, const FString& DefaultString);
	};
}

