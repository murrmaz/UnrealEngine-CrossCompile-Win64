// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "Internationalization/Text.h"
#include "Templates/Function.h"
#include "VerseReadOnlyDomains.h"

struct FAssetData;
namespace UE::Editor::DataStorage { class ICoreProvider; }

namespace VerseContentBrowser
{
	/**
	 * Returns the full path of the folder of the module at VersePath: the folder of a root of FolderRoots with the longest Verse path at or
	 * above VersePath, joined with the rest of VersePath. Of the roots with that Verse path, the first one with the folder wins, and a root
	 * with no folder is skipped. Empty when no root holds VersePath, or when DirectoryExists finds no such folder, as for a module defined
	 * in a Verse file
	 */
	FString FindModuleFolder(FStringView VersePath, TConstArrayView<FVersePackagePath> FolderRoots, TFunctionRef<bool(const FString& Directory)> DirectoryExists);

	/** A folder of a module, with the root of the folder roots which holds it */
	struct FVerseModuleFolder
	{
		/** The full path of the folder */
		FString Folder;

		/** The package or the plugin which holds Folder, in the folder roots given to FindModuleFolders */
		const FVersePackagePath* Root = nullptr;
	};

	/**
	 * Returns each folder of the module at VersePath in each root of FolderRoots at or above VersePath, as a module can have a folder in
	 * several plugins. Roots which share one folder, such as a plugin and its package, give it once
	 */
	TArray<FVerseModuleFolder> FindModuleFolders(FStringView VersePath, TConstArrayView<FVersePackagePath> FolderRoots, TFunctionRef<bool(const FString& Directory)> DirectoryExists);

	/** Returns whether Directory exists with the case of its last folder name. A disk which ignores case finds Directory in any case */
	bool DirectoryExistsInCase(const FString& Directory);

	/**
	 * Keeps the answers of DirectoryExistsInCase, HoldsLegacyModuleFiles and FindFilesInFolderTree on the game thread while the object lives,
	 * as a menu checks the folders of many sibling modules. A change on disk while the object lives is not in the kept answers, so a check after a dialog runs with
	 * no active object
	 */
	class FScopedFolderQueryCache
	{
	public:
		FScopedFolderQueryCache();
		~FScopedFolderQueryCache();
		UE_NONCOPYABLE(FScopedFolderQueryCache);

	private:
		bool bIsActive = false;
	};

	/** Returns whether FolderA and FolderB are one folder, with no regard to case on Windows only, as FPaths::IsSamePath */
	bool IsSameFolder(const FString& FolderA, const FString& FolderB);

	/**
	 * Returns the package or the plugin of Packages and Plugins with the deepest folder which holds the file or the folder at Path, a
	 * read-only one first, as a plugin and its package share a folder. Returns null when no folder holds Path
	 */
	const FVersePackagePath* FindRootOfDiskPath(const FString& Path, TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins);

	/** Why the project cannot change a file or a folder on disk */
	enum class EDiskEditBlock : uint8
	{
		None,

		/** No package or plugin holds the path, also at the end of the links on disk above its package or plugin */
		NoRoot,

		/** The deepest package or plugin which holds the path is read-only, also at the end of the links on disk above it */
		ReadOnly,

		/**
		 * A link on disk, such as a junction, a symlink or a hard link, is the path, a folder between the path and its package or plugin, or a
		 * file below the folder
		 */
		Link,

		/** The folder holds the folder of another package or plugin */
		HoldsRoot,

		/** The editor cannot open the path to find where it leads on disk */
		Unresolved,
	};

	/** The result of CheckDiskEdit */
	struct FDiskEditCheck
	{
		EDiskEditBlock Block = EDiskEditBlock::None;

		/** The package or the plugin which holds the path, or the one which blocks the edit for ReadOnly and HoldsRoot. Null for NoRoot */
		const FVersePackagePath* Root = nullptr;

		/** The full path of the link for Link, or of the path for Unresolved */
		FString Path;
	};

	/** What CheckDiskEdit checks besides the path */
	enum class EDiskEditScope : uint8
	{
		/** The file or the folder at the path alone */
		Path,

		/** Also the packages and the plugins inside the folder, which an edit of the folder changes. Reads no disk */
		Folder,

		/** Also each link and each .verse file with a hard link below the folder, as the delete of the folder changes them. Reads each folder below */
		FolderTree,
	};

	/**
	 * Returns whether the project can change the file or the folder at Path, and the package or the plugin of Packages and Plugins which holds it.
	 * Keeps the links which it follows above each package and plugin for the rest of the frame. Call ForgetResolvedRoots after a dialog, as a
	 * dialog waits for the user with no new frame
	 */
	FDiskEditCheck CheckDiskEdit(const FString& Path, EDiskEditScope Scope, TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins);

	/** Makes CheckDiskEdit follow the links above each package and plugin again */
	void ForgetResolvedRoots();

	/** Returns the reason why the edit Verb of the item Name cannot run, for Check with a block */
	FText MakeDiskEditError(const FText& Verb, const FString& Name, const FDiskEditCheck& Check);

	/** Returns the full paths of the files of Folder and of its subfolders with the extension Extension, such as .verse, with no link */
	TArray<FString> FindFilesInFolderTree(const FString& Folder, FStringView Extension);

	/**
	 * Returns whether the package in the folder PackageDir holds a legacy .vmodule file of the asset registry, which can give a folder of the
	 * package another module
	 */
	bool HoldsLegacyModuleFiles(const FString& PackageDir);

	/**
	 * Returns whether a legacy .vmodule file is on disk in the folder RootDir of a package or a plugin, or in a folder below it, also one which
	 * the asset registry does not list yet. Reads each folder below RootDir
	 */
	bool HoldsLegacyModuleFilesOnDisk(const FString& RootDir);

	/** What finds an item on disk: the row of its asset, or the Verse path of its folder. Both are empty for an item with neither */
	struct FVerseItemDiskSource
	{
		/** The name of the item */
		FString Name;

		/** The TEDS row of the asset of the item, which a rename of the asset keeps */
		UE::Editor::DataStorage::RowHandle AssetRow = UE::Editor::DataStorage::InvalidRowHandle;

		/** The Verse path of a domain, a module or a virtual module */
		FString FolderVersePath;

		bool bIsVirtualModule = false;
	};

	/** Returns the full path of the package file of Asset, or an empty string for a cooked asset and for a file which does not exist */
	FString FindAssetFileOnDisk(const FAssetData& Asset);

	/** Returns what finds the item of Row on disk. A class, an interface, a function or a field with no asset gets an empty source */
	FVerseItemDiskSource MakeItemDiskSource(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row);

	/**
	 * Returns the full path on disk of Source: the package file of its asset, the folder of a domain or a module in Packages, or the folder
	 * of a virtual module in Plugins. Empty for an empty source, for a cooked asset, and for a file or a folder which does not exist
	 */
	FString FindPathOnDisk(const UE::Editor::DataStorage::ICoreProvider& Storage, const FVerseItemDiskSource& Source,
		TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins);
} // namespace VerseContentBrowser
