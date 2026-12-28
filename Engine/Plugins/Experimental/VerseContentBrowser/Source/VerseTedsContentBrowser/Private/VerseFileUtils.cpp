// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseFileUtils.h"

#include "VerseAssetUtils.h"
#include "VerseExtraItems.h"

#include "AssetRegistry/AssetData.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "TedsAssetDataColumns.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Paths.h"

namespace VerseContentBrowser
{
	FString FindModuleFolder(FStringView VersePath, TConstArrayView<FVersePackagePath> FolderRoots, TFunctionRef<bool(const FString& Directory)> DirectoryExists)
	{
		auto TrimVersePath = [](FStringView RootVersePath)
		{
			RootVersePath.TrimEndInline();
			if (RootVersePath.EndsWith(TEXT('/')))
			{
				RootVersePath.LeftChopInline(1);
			}
			return RootVersePath;
		};
		TArray<const FVersePackagePath*> Roots;
		int32 RootVersePathLen = 0;
		for (const FVersePackagePath& Candidate : FolderRoots)
		{
			const int32 CandidateLen = TrimVersePath(Candidate.VersePath).Len();
			if (Candidate.DirPath.IsEmpty() || !IsAtOrBelowVersePath(VersePath, Candidate.VersePath) || CandidateLen < RootVersePathLen)
			{
				continue;
			}
			if (CandidateLen > RootVersePathLen)
			{
				Roots.Reset();
				RootVersePathLen = CandidateLen;
			}
			Roots.Add(&Candidate);
		}

		// Plugins can share a Verse path, such as /Fortnite.com, and the folder of a module can be in any of them
		FString Remainder(VersePath.RightChop(RootVersePathLen));
		Remainder.TrimCharInline(TEXT('/'), nullptr);
		for (const FVersePackagePath* Root : Roots)
		{
			FString Directory = FPaths::ConvertRelativePathToFull(Remainder.IsEmpty() ? Root->DirPath : FPaths::Combine(Root->DirPath, Remainder));
			FPaths::NormalizeDirectoryName(Directory);
			if (DirectoryExists(Directory))
			{
				return Directory;
			}
		}
		return FString();
	}

	FVerseItemDiskSource MakeItemDiskSource(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
	{
		FVerseItemDiskSource Source{ .Name = GetVersePathNameString(Storage, Row) };
		if (IsVerseFolder(Storage, Row))
		{
			Source.FolderVersePath = GetItemVersePath(Storage, Row);
			Source.bIsVirtualModule = Storage.HasColumns<FVerseVirtualModuleTag>(Row);
			return Source;
		}
		Source.AssetRow = FindItemAssetRow(Storage, Row);
		return Source;
	}

	FString FindPathOnDisk(const UE::Editor::DataStorage::ICoreProvider& Storage, const FVerseItemDiskSource& Source,
		TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins)
	{
		if (!Source.FolderVersePath.IsEmpty())
		{
			// A virtual module is a folder of assets of a plugin. The folder of a package of Verse C++ code is its source folder, so it holds
			// no asset folder
			return FindModuleFolder(Source.FolderVersePath, Source.bIsVirtualModule ? Plugins : Packages, [](const FString& Directory)
			{
				return IFileManager::Get().DirectoryExists(*Directory);
			});
		}

		// The Content Browser shows no file entry for a cooked package, as its file is a cooked copy
		const FAssetDataColumn_Experimental* AssetData =
			Storage.IsRowAssigned(Source.AssetRow) ? Storage.GetColumn<FAssetDataColumn_Experimental>(Source.AssetRow) : nullptr;
		FPackagePath PackagePath;
		if (!AssetData || AssetData->AssetData.HasAnyPackageFlags(PKG_Cooked | PKG_FilterEditorOnly)
			|| !FPackagePath::TryFromMountedName(AssetData->AssetData.PackageName.ToString(), PackagePath)
			|| !FPackageName::DoesPackageExist(PackagePath, &PackagePath))
		{
			return FString();
		}
		// The asset registry answers DoesPackageExist, and it learns of a file deleted outside the editor only later
		const FString Filename = FPaths::ConvertRelativePathToFull(PackagePath.GetLocalFullPath());
		return FPaths::FileExists(Filename) ? Filename : FString();
	}
} // namespace VerseContentBrowser
