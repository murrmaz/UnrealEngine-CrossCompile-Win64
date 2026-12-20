// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include <limits>
#include "VerseTemplateDescriptor.generated.h"

class FJsonObject;

USTRUCT()
struct FVerseTemplateReplacement
{
	GENERATED_BODY()

public:
	/** Replacement display title */
	UPROPERTY()
	FString Title;

	/** String to find and replace in the file */
	UPROPERTY()
	FString Token;
};

/**
 * Verse script template descriptor
 */
USTRUCT()
struct FVerseTemplateDescriptor
{
	GENERATED_BODY()

public:
	/** Script template title */
	UPROPERTY()
	FString Title;

	/** Script template description */
	UPROPERTY()
	FString Description;

	/** Whether it's a component script template */
	UPROPERTY()
	bool IsComponent = false;

	/** Sorting priority in the template list; lower values are listed first */
	UPROPERTY()
	float SortPriority = std::numeric_limits<float>::max();

	/** List of tokens to replace in the template */
	UPROPERTY()
	TArray<FVerseTemplateReplacement> Replacements;

	/** 
	 * If not empty, a user must have at least one of the specified entitlements in order to use this template
	 * For example: VKCreateUGCEarlyAccess, VKCreateUGCPartner, VKCreateUGCEpicDeveloper
	 * If empty, no entitlements required
	 */
	UPROPERTY()
	TArray<FString> RequiredEntitlements;

public:
	/** Reads the Verse script template descriptor from the specified file */
	bool ReadFromFile(const TCHAR* FileName);

	/** Reads the Verse script template descriptor from the given json string */
	bool Read(const FString& JsonString);

	/** Reads the Verse script template descriptor from the given json object */
	bool Read(const TSharedRef<FJsonObject>& JsonObject);
};