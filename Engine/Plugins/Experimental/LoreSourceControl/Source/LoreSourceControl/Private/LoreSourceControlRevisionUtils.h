// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "ILoreSourceControlConflictResolutionController.h"

namespace LoreSourceControlRevisionUtils
{

/**
 * Writes the given revision of each of the given files to the path InFuncFilePath returns for it, unless a file is already there.
 */
void ExtractFiledata(const FString& InRepositoryRoot, const TArray<FString>& InFiles, const FString& InRevision, TFunctionRef<FString(const FString&)> InFuncFilePath, TArray<FString>& OutMessages, TArray<FString>& OutWarnings, TArray<FString>& OutErrors);

/**
 * Writes the metadata and the thumbnail of the given revision of each of the given files to the paths the functions return for it, unless both are already there.
 */
void ExtractMetadata(const FString& InRepositoryRoot, const TArray<FString>& InFiles, const FString& InRevision, TFunctionRef<FString(const FString&)> InFuncJsonPath, TFunctionRef<FString(const FString&)> InFuncThumbnailPath, TArray<FString>& OutMessages, TArray<FString>& OutWarnings, TArray<FString>& OutErrors);

/**
 * Populates the fields of a single revision from the metadata and thumbnail files ExtractMetadata wrote.
 * @return false if the metadata file exists but cannot be read.
 */
bool ExtractRevisionData(FLoreSourceControlConflictData::FRevision& OutData, const FString& InPathMetadata, const FString& InPathThumbnail);

/**
 * Diffs the first revision of the given file against each of the other revisions, loading them from their revision files.
 * @return true if any of the revisions was diffed.
 */
bool Diff(const FString& InFile, const TArray<FLoreSourceControlConflictData::FRevision>& InRevisions);

}
