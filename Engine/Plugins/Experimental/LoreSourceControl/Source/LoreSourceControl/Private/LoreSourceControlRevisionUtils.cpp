// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlRevisionUtils.h"
#include "LoreSourceControlAPI.h"
#include "LoreSourceControlCached.h"
#include "LoreSourceControlRevision.h"
#include "LoreSourceControlSchema.h"
#include "LoreSourceControlUtils.h"
#include "AssetToolsModule.h"
#include "Async/ParallelFor.h"
#include "DiffUtils.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "ISourceControlModule.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

namespace LoreSourceControlRevisionUtils
{

void ExtractFiledata(const FString& InRepositoryRoot, const TArray<FString>& InFiles, const FString& InRevision, TFunctionRef<FString(const FString&)> InFuncFilePath, TArray<FString>& OutMessages, TArray<FString>& OutWarnings, TArray<FString>& OutErrors)
{
	UE_LOGF(LogSourceControl, Verbose, "Extracting filedata using %ls.", *InRevision);

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

	const int32 NumFiles = InFiles.Num();
	TArray<TArray<FString>> PerFileMessages;
	TArray<TArray<FString>> PerFileWarnings;
	TArray<TArray<FString>> PerFileErrors;
	PerFileMessages.SetNum(NumFiles);
	PerFileWarnings.SetNum(NumFiles);
	PerFileErrors.SetNum(NumFiles);

	ParallelFor(NumFiles,
		[&InRepositoryRoot, &InFiles, &InRevision, &InFuncFilePath, &PlatformFile, &PerFileMessages, &PerFileWarnings, &PerFileErrors] (int32 Index)
		{
			const FString FileDst = InFuncFilePath(InFiles[Index]);
			if (!FPaths::FileExists(FileDst))
			{
				PlatformFile.CreateDirectoryTree(*FPaths::GetPath(FileDst));
				LoreSourceControlAPI::RunFileWriteByPath(InRepositoryRoot, InRevision, InFiles[Index], FileDst, PerFileMessages[Index], PerFileWarnings[Index], PerFileErrors[Index]);
			}
		}
	);

	for (int32 Index = 0; Index < NumFiles; ++Index)
	{
		OutMessages.Append(MoveTemp(PerFileMessages[Index]));
		OutWarnings.Append(MoveTemp(PerFileWarnings[Index]));
		OutErrors.Append(MoveTemp(PerFileErrors[Index]));
	}
}



void ExtractMetadata(const FString& InRepositoryRoot, const TArray<FString>& InFiles, const FString& InRevision, TFunctionRef<FString(const FString&)> InFuncJsonPath, TFunctionRef<FString(const FString&)> InFuncThumbnailPath, TArray<FString>& OutMessages, TArray<FString>& OutWarnings, TArray<FString>& OutErrors)
{
	FLoreSourceControlSnapshotPtr Revision;
	if (LoreSourceControlAPI::RunRevisionInfo(InRepositoryRoot, InRevision, TArray<FString>(), OutMessages, OutWarnings, OutErrors, Revision))
	{
		const FString BranchName = LoreSourceControlCached::GetBranchNameFromRevision(InRepositoryRoot, Revision->Id, /*bUpdateCache*/true);

		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

		const int32 NumFiles = InFiles.Num();
		TArray<TArray<FString>> PerFileMessages;
		TArray<TArray<FString>> PerFileWarnings;
		TArray<TArray<FString>> PerFileErrors;
		PerFileMessages.SetNum(NumFiles);
		PerFileWarnings.SetNum(NumFiles);
		PerFileErrors.SetNum(NumFiles);

		ParallelFor(NumFiles,
			[&InRepositoryRoot, &InFiles, &Revision, &BranchName, &InFuncJsonPath, &InFuncThumbnailPath, &PlatformFile, &PerFileMessages, &PerFileWarnings, &PerFileErrors] (int32 Index)
			{
				const FString& FileName = InFiles[Index];

				const FString MetaJsonFile = InFuncJsonPath(FileName);
				const FString ThumbnailFile = InFuncThumbnailPath(FileName);

				const bool bMetaJsonExists = FPaths::FileExists(MetaJsonFile);
				const bool bThumbnailExists = FPaths::FileExists(ThumbnailFile);
				if (!bMetaJsonExists || !bThumbnailExists)
				{
					FString AssetName;
					FString AssetClass;
					FString MetaJsonAddress;
					FString ThumbnailAddress;
					if (LoreSourceControlAPI::RunFileMetadataGet(InRepositoryRoot, Revision->Id, FileName, TArray<FString>(), PerFileMessages[Index], PerFileWarnings[Index], PerFileErrors[Index], AssetName, AssetClass, MetaJsonAddress, ThumbnailAddress))
					{
						// Already extracted files are kept, as Lore doesn't write over existing files
						if (!bMetaJsonExists)
						{
							// Build metadata.
							FLoreSourceControlMetadata Metadata;
							Metadata.Extended.SnapshotDescription = Revision->Message;
							Metadata.Extended.SnapshotId = Revision->Id;
							Metadata.Extended.SnapshotSequence = Revision->Sequence;
							Metadata.Extended.CreatedAt = Revision->CreatedAt;
							Metadata.Extended.User.Id = Revision->CreatedById;
							Metadata.Extended.User.DisplayName = Revision->CreatedBy;
							Metadata.Extended.FileSize = 0;
							Metadata.Extended.bDeleted = false;
							Metadata.Extended.BranchId = Revision->BranchId;
							Metadata.Extended.BranchName = BranchName;

							// Read the metadata json if it's available.
							if (!MetaJsonAddress.IsEmpty())
							{
								PlatformFile.CreateDirectoryTree(*FPaths::GetPath(MetaJsonFile));
								if (LoreSourceControlAPI::RunFileWriteByAddress(InRepositoryRoot, MetaJsonAddress, MetaJsonFile, PerFileMessages[Index], PerFileWarnings[Index], PerFileErrors[Index]))
								{
									FString JsonText;
									if (FFileHelper::LoadFileToString(JsonText, *MetaJsonFile))
									{
										Metadata.FromJson(JsonText);
									}
								}
							}

							// Update the metadata with asset information.
							TArray<TSharedRef<FLoreSourceControlRevision, ESPMode::ThreadSafe>> Revisions;
							if (LoreSourceControlAPI::RunFileHistory(InRepositoryRoot, Revision->Id, FileName, 1, MAX_uint32, PerFileMessages[Index], PerFileWarnings[Index], PerFileErrors[Index], Revisions) && !Revisions.IsEmpty())
							{
								Metadata.Extended.FileSize = Revisions[0]->GetFileSize();
								Metadata.Extended.bDeleted = Revisions[0]->GetAction() == TEXT("delete");
							}

							// Write the metadata to disk.
							FFileHelper::SaveStringToFile(Metadata.ToJson(), *MetaJsonFile);
						}

						// The thumbnail.
						if (!bThumbnailExists && !ThumbnailAddress.IsEmpty())
						{
							PlatformFile.CreateDirectoryTree(*FPaths::GetPath(ThumbnailFile));
							LoreSourceControlAPI::RunFileWriteByAddress(InRepositoryRoot, ThumbnailAddress, ThumbnailFile, PerFileMessages[Index], PerFileWarnings[Index], PerFileErrors[Index]);
						}
					}
				}
			}
		);

		for (int32 Index = 0; Index < NumFiles; ++Index)
		{
			OutMessages.Append(MoveTemp(PerFileMessages[Index]));
			OutWarnings.Append(MoveTemp(PerFileWarnings[Index]));
			OutErrors.Append(MoveTemp(PerFileErrors[Index]));
		}
	}
}



bool ExtractRevisionData(FLoreSourceControlConflictData::FRevision& OutData, const FString& InPathMetadata, const FString& InPathThumbnail)
{
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

	bool bThumbnailExists = PlatformFile.FileExists(*InPathThumbnail);
	if (bThumbnailExists)
	{
		OutData.ThumbFileName = InPathThumbnail;
	}

	bool bMetadataExists = PlatformFile.FileExists(*InPathMetadata);
	if (bMetadataExists)
	{
		// Not using streaming Json here, but the files are very small so should not be noticeable.

		FString JsonText;

		if (!FFileHelper::LoadFileToString(JsonText, *InPathMetadata))
		{
			UE_LOGF(LogSourceControl, Warning, "Could not read metadata file: %ls.", *InPathMetadata);
			return false;
		}

		FLoreSourceControlMetadata Metadata;
		if (!Metadata.FromJson(JsonText))
		{
			UE_LOGF(LogSourceControl, Warning, "Could not parse metadata file: %ls.", *InPathMetadata);
			return false;
		}

		OutData.UserName = Metadata.Extended.User.DisplayName;
		OutData.UserId = Metadata.Extended.User.Id;
		OutData.AssetName = Metadata.AssetName.IsEmpty() ? OutData.AssetName : Metadata.AssetName;
		OutData.AssetClass = Metadata.AssetClass.IsEmpty() ? OutData.AssetClass : Metadata.AssetClass;
		OutData.AssetColor = (Metadata.AssetColor.IsEmpty())
			? FColor::Transparent
			: FColor::FromHex(Metadata.AssetColor);
		OutData.RevisionId = Metadata.Extended.SnapshotId;
		OutData.RevisionSequence = Metadata.Extended.SnapshotSequence;
		OutData.RevisionDescription = Metadata.Extended.SnapshotDescription;
		OutData.RevisionBranchId = Metadata.Extended.BranchId;
		OutData.RevisionBranchName = Metadata.Extended.BranchName;
		OutData.DateModified = Metadata.Extended.CreatedAt;
		OutData.Size = Metadata.Extended.FileSize;
		OutData.bDeleted = Metadata.Extended.bDeleted;

		OutData.Tags.Reserve(Metadata.Tags.Num());
		for (const FLoreSourceControlMetadata::FTag& Tag : Metadata.Tags)
		{
			OutData.Tags.Add(Tag.Name, Tag.Value);
		}
	}
	
	return true;
}

bool Diff(const FString& InFile, const TArray<FLoreSourceControlConflictData::FRevision>& InRevisions)
{
	if (InRevisions.Num() < 2)
	{
		return false;
	}

	// Loads a copy of the revision file as a diff package, named after the revision and full path so that neither revisions nor same-named files collide
	const auto LoadAsset = [&InFile](const FLoreSourceControlConflictData::FRevision& Revision) -> UObject*
	{
		IFileManager::Get().MakeDirectory(*FPaths::DiffDir(), true);

		const FString FileId = FPaths::MakeValidFileName(Revision.RevisionId);
		const uint32 PathHash = GetTypeHash(FPaths::ConvertRelativePathToFull(InFile));
		const FString FileTemp = FPaths::ConvertRelativePathToFull(
			FString::Printf(TEXT("%stemp-%s-%08x-%s"), *FPaths::DiffDir(), *FileId, PathHash, *FPaths::GetCleanFilename(InFile))
		);

		if (!FPaths::FileExists(FileTemp))
		{
			if (!FPlatformFileManager::Get().GetPlatformFile().CopyFile(*FileTemp, *Revision.RevisionFileName))
			{
				return nullptr;
			}
		}

		const FPackagePath PathOriginal = FPackagePath::FromLocalPath(InFile);
		const FPackagePath PathTemp = FPackagePath::FromLocalPath(FileTemp);

		if (UPackage* Package = DiffUtils::LoadPackageForDiff(PathTemp, PathOriginal))
		{
			const FString AssetName = FPaths::GetBaseFilename(InFile);
			if (UObject* Asset = FindObject<UObject>(Package, *AssetName))
			{
				return Asset;
			}
			else
			{
				return Package->FindAssetInPackage();
			}
		}

		return nullptr;
	};

	const auto MakeRevisionInfo = [](const FLoreSourceControlConflictData::FRevision& Revision)
	{
		FRevisionInfo RevisionInfo;
		RevisionInfo.Revision = Revision.RevisionId;
		RevisionInfo.Changelist = StaticCast<int32>(Revision.RevisionSequence);
		RevisionInfo.Date = Revision.DateModified;
		return RevisionInfo;
	};

	IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();

	int32 NumDiffs = 0;

	UObject* FirstAsset = LoadAsset(InRevisions[0]);
	if (FirstAsset != nullptr)
	{
		for (int32 Index = 1; Index < InRevisions.Num(); ++Index)
		{
			if (UObject* Asset = LoadAsset(InRevisions[Index]))
			{
				AssetTools.DiffAssets(FirstAsset, Asset, MakeRevisionInfo(InRevisions[0]), MakeRevisionInfo(InRevisions[Index]));
				++NumDiffs;
			}
		}
	}

	return (NumDiffs > 0);
}

}
