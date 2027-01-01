// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseFileUtils.h"

#include "VerseAssetUtils.h"
#include "VerseExtraItems.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "TedsAssetDataColumns.h"
#include "HAL/FileManager.h"
#include "Misc/Optional.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/Paths.h"

#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#elif PLATFORM_MAC || PLATFORM_UNIX
#include <stdlib.h>
#include <sys/stat.h>
#endif

#define LOCTEXT_NAMESPACE "VerseFileUtils"

namespace VerseContentBrowser
{
	namespace Private
	{
		/**
		 * Returns the full path of the folder of Remainder below RootDir, or an empty string when DirectoryExists misses one of its folders.
		 * DirectoryExists tests each level of Remainder, as each level is a module, whose name has case
		 */
		static FString FindFolderBelowRoot(const FString& RootDir, FStringView Remainder, TFunctionRef<bool(const FString& Directory)> DirectoryExists)
		{
			FString Folder = FPaths::ConvertRelativePathToFull(RootDir);
			FPaths::NormalizeDirectoryName(Folder);
			TArray<FString> Levels;
			FString(Remainder).ParseIntoArray(Levels, TEXT("/"));
			if (Levels.IsEmpty())
			{
				// The root folder of a package or a plugin is no module, so a disk which ignores case finds it in any case
				return (DirectoryExists(Folder) || IFileManager::Get().DirectoryExists(*Folder)) ? Folder : FString();
			}
			for (const FString& Level : Levels)
			{
				Folder = FPaths::Combine(Folder, Level);
				if (!DirectoryExists(Folder))
				{
					return FString();
				}
			}
			return Folder;
		}

		/** The subfolder names of a folder, kept by FScopedFolderQueryCache */
		struct FSubfolderNames
		{
			FString Folder;
			TArray<FString> Names;
		};

		/** The answers kept by the active FScopedFolderQueryCache */
		struct FFolderQueryCache
		{
			/** A disk with case can hold two folders which differ only by case, so the folders are compared with case */
			TArray<FSubfolderNames> Subfolders;

			/** Whether each package holds a legacy .vmodule file, by the folder of the package, from HoldsLegacyModuleFiles */
			TMap<FString, bool> HoldsLegacyFilesByPackageDir;

			/** The files of each folder tree, by the folder and the extension, from FindFilesInFolderTree */
			TMap<FString, TArray<FString>> FilesByFolderTree;
		};

		static TOptional<FFolderQueryCache> ActiveCache;

		static FFolderQueryCache* FindActiveCache()
		{
			return ActiveCache.IsSet() && IsInGameThread() ? &ActiveCache.GetValue() : nullptr;
		}

#if PLATFORM_WINDOWS
		/** Returns the full path of Path for the Windows file functions, with the prefix \\?\ for a long path, as FWindowsPlatformFile gives it */
		static FString MakeWindowsPath(const FString& Path)
		{
			FString NativePath = FPaths::ConvertRelativePathToFull(Path);
			FPaths::NormalizeDirectoryName(NativePath);
			FPaths::MakePlatformFilename(NativePath);
			if (NativePath.Len() >= MAX_PATH && !NativePath.StartsWith(TEXT("\\\\?\\")))
			{
				NativePath = NativePath.StartsWith(TEXT("\\\\")) ? TEXT("\\\\?\\UNC") + NativePath.RightChop(1) : TEXT("\\\\?\\") + NativePath;
			}
			return NativePath;
		}
#endif

		/**
		 * Returns true when Path is a link to another place on disk, such as a junction or a symlink. A file or a folder of a cloud drive, such
		 * as OneDrive, is a reparse point on Windows as IsSymlink reports it, but it is no link
		 */
		static bool IsLinkOnDisk(const TCHAR* Path)
		{
			if (!IFileManager::Get().IsSymlink(Path))
			{
				return false;
			}
#if PLATFORM_WINDOWS
			WIN32_FIND_DATAW Data;
			const HANDLE Handle = ::FindFirstFileW(*MakeWindowsPath(Path), &Data);
			if (Handle == INVALID_HANDLE_VALUE)
			{
				return true;
			}
			::FindClose(Handle);
			// A junction and a symlink are name surrogates, as EpicGames.Core FileUtils reads them
			return IsReparseTagNameSurrogate(Data.dwReserved0);
#else
			return true;
#endif
		}

		/**
		 * Calls Visit with each file and folder below Folder, and returns the first link found below it, such as a junction or a symlink, or
		 * an empty string. Visit gets no link, and the walk does not enter a link to a folder, which can lead back to a folder above it
		 */
		static FString WalkFolderTree(const FString& Folder, TFunctionRef<void(const TCHAR* Path, bool bIsDirectory)> Visit)
		{
			FString FirstLink;
			TArray<FString> Folders = { Folder };
			while (!Folders.IsEmpty())
			{
				const FString Current = Folders.Pop(EAllowShrinking::No);
				IFileManager::Get().IterateDirectory(*Current, [&FirstLink, &Folders, &Visit](const TCHAR* Path, bool bIsDirectory)
				{
					if (IsLinkOnDisk(Path))
					{
						if (FirstLink.IsEmpty())
						{
							FirstLink = Path;
						}
						return true;
					}
					if (bIsDirectory)
					{
						Folders.Add(Path);
					}
					Visit(Path, bIsDirectory);
					return true;
				});
			}
			return FirstLink;
		}

		/**
		 * Returns true when the file at Path has more than one name on disk, as a hard link gives it, so a write of the file also changes the
		 * file at its other names. False when the editor cannot open the file
		 */
		static bool HasOtherNamesOnDisk(const FString& Path)
		{
#if PLATFORM_WINDOWS
			const HANDLE Handle = ::CreateFileW(*MakeWindowsPath(Path), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
			if (Handle == INVALID_HANDLE_VALUE)
			{
				return false;
			}
			BY_HANDLE_FILE_INFORMATION Information;
			const bool bHasOtherNames = ::GetFileInformationByHandle(Handle, &Information) && Information.nNumberOfLinks > 1;
			::CloseHandle(Handle);
			return bHasOtherNames;
#elif PLATFORM_MAC || PLATFORM_UNIX
			struct stat Status;
			return stat(TCHAR_TO_UTF8(*FPaths::ConvertRelativePathToFull(Path)), &Status) == 0 && S_ISREG(Status.st_mode) && Status.st_nlink > 1;
#else
			return false;
#endif
		}

		/**
		 * Returns the full path of the file or the folder at Path, with each link on disk on the way followed to its target. Returns an empty
		 * string when the editor cannot open Path
		 */
		static FString ResolveLinksOnDisk(const FString& Path)
		{
			FString FullPath = FPaths::ConvertRelativePathToFull(Path);
			FPaths::NormalizeDirectoryName(FullPath);
#if PLATFORM_WINDOWS
			const HANDLE Handle = ::CreateFileW(*MakeWindowsPath(FullPath), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
			if (Handle == INVALID_HANDLE_VALUE)
			{
				return FString();
			}
			// A normalized name can fail on some network drives, where the name as opened still follows each link
			FString FinalPath;
			for (const DWORD NameFlag : { FILE_NAME_NORMALIZED, FILE_NAME_OPENED })
			{
				if (const DWORD Size = ::GetFinalPathNameByHandleW(Handle, nullptr, 0, NameFlag | VOLUME_NAME_DOS); Size > 0)
				{
					TArray<TCHAR> Buffer;
					Buffer.SetNumUninitialized(Size + 1);
					const DWORD Length = ::GetFinalPathNameByHandleW(Handle, Buffer.GetData(), Buffer.Num(), NameFlag | VOLUME_NAME_DOS);
					if (Length > 0 && Length < static_cast<DWORD>(Buffer.Num()))
					{
						FinalPath = FString::ConstructFromPtrSize(Buffer.GetData(), static_cast<int32>(Length));
						break;
					}
				}
			}
			::CloseHandle(Handle);
			// GetFinalPathNameByHandle gives the long path form, such as \\?\D:\Project or \\?\UNC\Server\Project
			if (FinalPath.StartsWith(TEXT("\\\\?\\UNC\\")))
			{
				FinalPath = TEXT("\\\\") + FinalPath.RightChop(8);
			}
			else if (FinalPath.StartsWith(TEXT("\\\\?\\")))
			{
				FinalPath.RightChopInline(4);
			}
			FPaths::NormalizeFilename(FinalPath);
			return FinalPath;
#elif PLATFORM_MAC || PLATFORM_UNIX
			FString ResolvedPath;
			if (char* Resolved = realpath(TCHAR_TO_UTF8(*FullPath), nullptr))
			{
				ResolvedPath = UTF8_TO_TCHAR(Resolved);
				free(Resolved);
			}
			return ResolvedPath;
#else
			return FullPath;
#endif
		}

		/**
		 * Returns the folder of Root with each link followed by ResolveLinksOnDisk. A folder which the editor cannot open keeps its path, as only
		 * a link can lead to another place. Returns an empty path when the folder or a folder above it is a link which the editor cannot follow,
		 * as it can lead anywhere
		 */
		static FString ResolveRootOnDisk(const FVersePackagePath& Root)
		{
			const FString FollowedDir = ResolveLinksOnDisk(Root.DirPath);
			if (!FollowedDir.IsEmpty())
			{
				return FollowedDir;
			}
			FString FullDir = FPaths::ConvertRelativePathToFull(Root.DirPath);
			FPaths::NormalizeDirectoryName(FullDir);
			for (FString Level = FullDir; !Level.IsEmpty(); Level = FPaths::GetPath(Level))
			{
				if (IsLinkOnDisk(*Level))
				{
					return FString();
				}
				if (FPaths::IsDrive(Level) || FPaths::GetPath(Level) == Level)
				{
					break;
				}
			}
			return Root.DirPath;
		}

		/** Changes in ForgetResolvedRoots, so the roots kept by ResolveRootsOnDisk in the current frame are followed again */
		static uint64 ResolvedRootsGeneration = 0;

		/**
		 * Returns Roots with each folder from ResolveRootOnDisk, in the same order. Keeps the followed folders for the rest of the frame, as the
		 * view checks each selected item on its own and each check follows each root
		 */
		static TArray<FVersePackagePath> ResolveRootsOnDisk(TConstArrayView<FVersePackagePath> Roots)
		{
			check(IsInGameThread());
			static uint64 ResolvedFrame = MAX_uint64;
			static uint64 ResolvedGeneration = MAX_uint64;
			static TMap<FString, FString> ResolvedDirs;
			if (ResolvedFrame != GFrameCounter || ResolvedGeneration != ResolvedRootsGeneration)
			{
				ResolvedFrame = GFrameCounter;
				ResolvedGeneration = ResolvedRootsGeneration;
				ResolvedDirs.Reset();
			}
			TArray<FVersePackagePath> Resolved(Roots);
			for (FVersePackagePath& Root : Resolved)
			{
				if (Root.DirPath.IsEmpty())
				{
					continue;
				}
				const FString* ResolvedDir = ResolvedDirs.Find(Root.DirPath);
				Root.DirPath = ResolvedDir ? *ResolvedDir : ResolvedDirs.Add(Root.DirPath, ResolveRootOnDisk(Root));
			}
			return Resolved;
		}
	}

	void ForgetResolvedRoots()
	{
		check(IsInGameThread());
		++Private::ResolvedRootsGeneration;
	}

	bool DirectoryExistsInCase(const FString& Directory)
	{
		// The list of the parent folder, as GetFilenameOnDisk gives the case of the disk on Windows only
		if (!IFileManager::Get().DirectoryExists(*Directory))
		{
			return false;
		}
		const FString Name = FPaths::GetCleanFilename(Directory);
		const FString Parent = FPaths::GetPath(Directory);
		if (Private::FFolderQueryCache* Cache = Private::FindActiveCache())
		{
			const Private::FSubfolderNames* Kept = Cache->Subfolders.FindByPredicate([&Parent](const Private::FSubfolderNames& Candidate)
			{
				return Candidate.Folder.Equals(Parent, ESearchCase::CaseSensitive);
			});
			if (!Kept)
			{
				Private::FSubfolderNames& Listed = Cache->Subfolders.Add_GetRef({ .Folder = Parent });
				IFileManager::Get().IterateDirectory(*Parent, [&Listed](const TCHAR* Path, bool bIsDirectory)
				{
					if (bIsDirectory)
					{
						Listed.Names.Add(FPaths::GetCleanFilename(Path));
					}
					return true;
				});
				Kept = &Listed;
			}
			return Kept->Names.ContainsByPredicate([&Name](const FString& Candidate) { return Candidate.Equals(Name, ESearchCase::CaseSensitive); });
		}
		bool bIsFound = false;
		IFileManager::Get().IterateDirectory(*Parent, [&Name, &bIsFound](const TCHAR* Path, bool bIsDirectory)
		{
			bIsFound = bIsDirectory && FPaths::GetCleanFilename(Path).Equals(Name, ESearchCase::CaseSensitive);
			return !bIsFound;
		});
		return bIsFound;
	}

	FScopedFolderQueryCache::FScopedFolderQueryCache()
	{
		check(IsInGameThread());
		// An inner object leaves the answers to the outer one
		if (!Private::ActiveCache.IsSet())
		{
			Private::ActiveCache.Emplace();
			bIsActive = true;
		}
	}

	FScopedFolderQueryCache::~FScopedFolderQueryCache()
	{
		if (bIsActive)
		{
			Private::ActiveCache.Reset();
		}
	}

	bool IsSameFolder(const FString& FolderA, const FString& FolderB)
	{
		// The case rule of FPaths::IsUnderDirectory, which FindRootOfDiskPath uses for the folders below a root
		FString FullA = FPaths::ConvertRelativePathToFull(FolderA);
		FString FullB = FPaths::ConvertRelativePathToFull(FolderB);
		FPaths::NormalizeDirectoryName(FullA);
		FPaths::NormalizeDirectoryName(FullB);
		return FPaths::IsSamePath(FullA, FullB);
	}

	const FVersePackagePath* FindRootOfDiskPath(const FString& Path, TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins)
	{
		const FString FullPath = FPaths::ConvertRelativePathToFull(Path);
		const FVersePackagePath* Root = nullptr;
		int32 RootDirLen = 0;
		for (const TConstArrayView<FVersePackagePath> Roots : { Packages, Plugins })
		{
			for (const FVersePackagePath& Candidate : Roots)
			{
				if (Candidate.DirPath.IsEmpty())
				{
					continue;
				}
				FString Dir = FPaths::ConvertRelativePathToFull(Candidate.DirPath);
				FPaths::NormalizeDirectoryName(Dir);
				const bool bIsDeeper = Dir.Len() > RootDirLen || (Dir.Len() == RootDirLen && Candidate.bIsReadOnly);
				if (bIsDeeper && (IsSameFolder(FullPath, Dir) || FPaths::IsUnderDirectory(FullPath, Dir)))
				{
					Root = &Candidate;
					RootDirLen = Dir.Len();
				}
			}
		}
		return Root;
	}

	FDiskEditCheck CheckDiskEdit(const FString& Path, EDiskEditScope Scope, TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins)
	{
		FString FullPath = FPaths::ConvertRelativePathToFull(Path);
		FPaths::NormalizeDirectoryName(FullPath);
		const FVersePackagePath* Root = FindRootOfDiskPath(FullPath, Packages, Plugins);
		if (!Root)
		{
			return { .Block = EDiskEditBlock::NoRoot };
		}
		if (Root->bIsReadOnly)
		{
			return { .Block = EDiskEditBlock::ReadOnly, .Root = Root };
		}
		// A link in the root, such as a junction from a folder of a package to another package, puts the files of the edit in another place
		FString RootDir = FPaths::ConvertRelativePathToFull(Root->DirPath);
		FPaths::NormalizeDirectoryName(RootDir);
		for (FString Level = FullPath; FPaths::IsUnderDirectory(Level, RootDir) && !FPaths::IsSamePath(Level, RootDir); Level = FPaths::GetPath(Level))
		{
			if (Private::IsLinkOnDisk(*Level))
			{
				return { .Block = EDiskEditBlock::Link, .Root = Root, .Path = Level };
			}
		}
		if (Scope != EDiskEditScope::Path)
		{
			// Another package or plugin can sit in the folder with a Verse path outside its module, such as a package of Epic in a folder of the project
			for (const TConstArrayView<FVersePackagePath> Roots : { Packages, Plugins })
			{
				const FVersePackagePath* InnerRoot = Roots.FindByPredicate([&FullPath](const FVersePackagePath& Candidate)
				{
					return !Candidate.DirPath.IsEmpty() && FPaths::IsUnderDirectory(Candidate.DirPath, FullPath) && !IsSameFolder(Candidate.DirPath, FullPath);
				});
				if (InnerRoot)
				{
					return { .Block = EDiskEditBlock::HoldsRoot, .Root = InnerRoot };
				}
			}
		}
		if (Scope == EDiskEditScope::FolderTree)
		{
			// The delete of a folder writes an empty text in each .verse file first, which changes a file with a hard link at its other name too
			FString HardLink;
			FString Link = Private::WalkFolderTree(FullPath, [&HardLink](const TCHAR* Path, bool bIsDirectory)
			{
				if (!bIsDirectory && HardLink.IsEmpty() && FStringView(Path).EndsWith(TEXTVIEW(".verse")) && Private::HasOtherNamesOnDisk(Path))
				{
					HardLink = Path;
				}
			});
			if (!Link.IsEmpty() || !HardLink.IsEmpty())
			{
				return { .Block = EDiskEditBlock::Link, .Root = Root, .Path = Link.IsEmpty() ? MoveTemp(HardLink) : MoveTemp(Link) };
			}
		}
		if (IFileManager::Get().FileExists(*FullPath) && Private::HasOtherNamesOnDisk(FullPath))
		{
			return { .Block = EDiskEditBlock::Link, .Root = Root, .Path = FullPath };
		}
		// A link at or above a root moves each path below it, so the path and the roots are compared again with each link followed. A path
		// with no link can still be inside a read-only root whose folder is a link into the editable root
		if (!IFileManager::Get().FileExists(*FullPath) && !IFileManager::Get().DirectoryExists(*FullPath))
		{
			return { .Root = Root };
		}
		const FString ResolvedPath = Private::ResolveLinksOnDisk(FullPath);
		if (ResolvedPath.IsEmpty())
		{
			return { .Block = EDiskEditBlock::Unresolved, .Root = Root, .Path = FullPath };
		}
		const TArray<FVersePackagePath> ResolvedPackages = Private::ResolveRootsOnDisk(Packages);
		const TArray<FVersePackagePath> ResolvedPlugins = Private::ResolveRootsOnDisk(Plugins);
		// The editor cannot follow some links, and a read-only root with such a link can lead to the path, so the edit cannot tell if the path
		// is read-only
		for (const TPair<TConstArrayView<FVersePackagePath>, TConstArrayView<FVersePackagePath>> RootsAndResolved : { MakeTuple(Packages, TConstArrayView<FVersePackagePath>(ResolvedPackages)), MakeTuple(Plugins, TConstArrayView<FVersePackagePath>(ResolvedPlugins)) })
		{
			for (int32 Index = 0; Index < RootsAndResolved.Key.Num(); ++Index)
			{
				const FVersePackagePath& UnresolvedRoot = RootsAndResolved.Key[Index];
				if (UnresolvedRoot.bIsReadOnly && !UnresolvedRoot.DirPath.IsEmpty() && RootsAndResolved.Value[Index].DirPath.IsEmpty())
				{
					return { .Block = EDiskEditBlock::Unresolved, .Root = &UnresolvedRoot, .Path = FPaths::ConvertRelativePathToFull(UnresolvedRoot.DirPath) };
				}
			}
		}
		// The resolved roots keep the order of Packages and Plugins
		auto FindRootOfResolvedRoot = [&ResolvedPackages, &ResolvedPlugins, Packages, Plugins](const FVersePackagePath* ResolvedRoot)
		{
			const int32 PackageIndex = ResolvedPackages.IndexOfByPredicate([ResolvedRoot](const FVersePackagePath& Candidate) { return &Candidate == ResolvedRoot; });
			const int32 PluginIndex = ResolvedPlugins.IndexOfByPredicate([ResolvedRoot](const FVersePackagePath& Candidate) { return &Candidate == ResolvedRoot; });
			return PackageIndex != INDEX_NONE ? &Packages[PackageIndex] : &Plugins[PluginIndex];
		};
		const FVersePackagePath* ResolvedRoot = FindRootOfDiskPath(ResolvedPath, ResolvedPackages, ResolvedPlugins);
		if (!ResolvedRoot)
		{
			return { .Block = EDiskEditBlock::NoRoot };
		}
		if (ResolvedRoot->bIsReadOnly)
		{
			return { .Block = EDiskEditBlock::ReadOnly, .Root = FindRootOfResolvedRoot(ResolvedRoot) };
		}
		if (Scope != EDiskEditScope::Path)
		{
			for (const TConstArrayView<FVersePackagePath> Roots : { TConstArrayView<FVersePackagePath>(ResolvedPackages), TConstArrayView<FVersePackagePath>(ResolvedPlugins) })
			{
				const FVersePackagePath* InnerRoot = Roots.FindByPredicate([&ResolvedPath](const FVersePackagePath& Candidate)
				{
					return !Candidate.DirPath.IsEmpty() && FPaths::IsUnderDirectory(Candidate.DirPath, ResolvedPath) && !IsSameFolder(Candidate.DirPath, ResolvedPath);
				});
				if (InnerRoot)
				{
					return { .Block = EDiskEditBlock::HoldsRoot, .Root = FindRootOfResolvedRoot(InnerRoot) };
				}
			}
		}
		return { .Root = Root };
	}

	FText MakeDiskEditError(const FText& Verb, const FString& Name, const FDiskEditCheck& Check)
	{
		const FText ItemName = FText::FromString(Name);
		const FText RootName = FText::FromString(Check.Root ? Check.Root->Name : FString());
		switch (Check.Block)
		{
		case EDiskEditBlock::NoRoot:
			return FText::Format(LOCTEXT("NoRoot", "Cannot {0} ``{1}``: no Verse package or plugin of the project holds it."), Verb, ItemName);
		case EDiskEditBlock::ReadOnly:
			return FText::Format(LOCTEXT("ReadOnlyRoot", "Cannot {0} ``{1}``: it belongs to ``{2}``, which the project uses but cannot edit."), Verb, ItemName, RootName);
		case EDiskEditBlock::Link:
			return FText::Format(LOCTEXT("Link", "Cannot {0} ``{1}``: ``{2}`` is a link to another place on disk. Remove the link and try again."), Verb, ItemName, FText::FromString(Check.Path));
		case EDiskEditBlock::HoldsRoot:
			return FText::Format(LOCTEXT("HoldsRoot", "Cannot {0} ``{1}``: it holds the root of the plugin ``{2}``."), Verb, ItemName, RootName);
		case EDiskEditBlock::Unresolved:
			return FText::Format(LOCTEXT("Unresolved", "Cannot {0} ``{1}``: the editor cannot open ``{2}``."), Verb, ItemName, FText::FromString(Check.Path));
		case EDiskEditBlock::None:
			break;
		}
		return FText();
	}

	TArray<FString> FindFilesInFolderTree(const FString& Folder, FStringView Extension)
	{
		// The check of one item reads the .verse files of its folder for several of its steps
		Private::FFolderQueryCache* Cache = Private::FindActiveCache();
		const FString CacheKey = Cache ? FString::Printf(TEXT("%s|%.*s"), *Folder, Extension.Len(), Extension.GetData()) : FString();
		if (const TArray<FString>* Kept = Cache ? Cache->FilesByFolderTree.Find(CacheKey) : nullptr)
		{
			return *Kept;
		}
		TArray<FString> FilePaths;
		Private::WalkFolderTree(Folder, [&FilePaths, Extension](const TCHAR* Path, bool bIsDirectory)
		{
			if (!bIsDirectory && FStringView(Path).EndsWith(Extension))
			{
				FilePaths.Add(Path);
			}
		});
		FilePaths.Sort();
		if (Cache)
		{
			Cache->FilesByFolderTree.Add(CacheKey, FilePaths);
		}
		return FilePaths;
	}

	bool HoldsLegacyModuleFiles(const FString& PackageDir)
	{
		Private::FFolderQueryCache* Cache = Private::FindActiveCache();
		if (const bool* Kept = Cache ? Cache->HoldsLegacyFilesByPackageDir.Find(PackageDir) : nullptr)
		{
			return *Kept;
		}
		// The files of the asset registry, which the Verse build compiles for a content package
		FString PackagePath;
		bool bHoldsLegacyFiles = false;
		if (FPackageName::TryConvertFilenameToLongPackageName(PackageDir / TEXT(""), PackagePath))
		{
			PackagePath.RemoveFromEnd(TEXT("/"));
			TArray<FName> VerseFiles;
			IAssetRegistry::GetChecked().GetVerseFilesByPath(FName(PackagePath), VerseFiles, /*bRecursive*/ true);
			bHoldsLegacyFiles = VerseFiles.ContainsByPredicate([](FName VerseFile) { return VerseFile.ToString().EndsWith(TEXT(".vmodule")); });
		}
		if (Cache)
		{
			Cache->HoldsLegacyFilesByPackageDir.Add(PackageDir, bHoldsLegacyFiles);
		}
		return bHoldsLegacyFiles;
	}

	bool HoldsLegacyModuleFilesOnDisk(const FString& RootDir)
	{
		// A .vmodule file in any folder of the package can give a module to another folder, such as a sibling folder renamed to the module
		// of the delete. A folder which the editor cannot list is also hidden from the Verse build, so a .vmodule file in it changes no module
		FString FullRootDir = FPaths::ConvertRelativePathToFull(RootDir);
		FPaths::NormalizeDirectoryName(FullRootDir);
		// A package holds many asset files, so the disk lists only the .vmodule files of each folder, and the walk checks only the folders
		// for a link, which can lead back to a folder above
		TArray<FString> Folders = { FullRootDir };
		while (!Folders.IsEmpty())
		{
			const FString Folder = Folders.Pop(EAllowShrinking::No);
			TArray<FString> ModuleFiles;
			IFileManager::Get().FindFiles(ModuleFiles, *(Folder / TEXT("*.vmodule")), /*Files=*/ true, /*Directories=*/ false);
			if (!ModuleFiles.IsEmpty())
			{
				return true;
			}
			TArray<FString> Subfolders;
			IFileManager::Get().FindFiles(Subfolders, *(Folder / TEXT("*")), /*Files=*/ false, /*Directories=*/ true);
			for (const FString& Subfolder : Subfolders)
			{
				if (const FString SubfolderPath = Folder / Subfolder; !Private::IsLinkOnDisk(*SubfolderPath))
				{
					Folders.Add(SubfolderPath);
				}
			}
		}
		return false;
	}

	FString FindModuleFolder(FStringView VersePath, TConstArrayView<FVersePackagePath> FolderRoots, TFunctionRef<bool(const FString& Directory)> DirectoryExists)
	{
		TArray<const FVersePackagePath*> Roots;
		int32 RootVersePathLen = 0;
		for (const FVersePackagePath& Candidate : FolderRoots)
		{
			const int32 CandidateLen = TrimVersePathEnd(Candidate.VersePath).Len();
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
			FString Directory = Private::FindFolderBelowRoot(Root->DirPath, Remainder, DirectoryExists);
			if (!Directory.IsEmpty())
			{
				return Directory;
			}
		}
		return FString();
	}

	TArray<FVerseModuleFolder> FindModuleFolders(FStringView VersePath, TConstArrayView<FVersePackagePath> FolderRoots, TFunctionRef<bool(const FString& Directory)> DirectoryExists)
	{
		TArray<FVerseModuleFolder> Folders;
		for (const FVersePackagePath& Root : FolderRoots)
		{
			if (Root.DirPath.IsEmpty() || !IsAtOrBelowVersePath(VersePath, Root.VersePath))
			{
				continue;
			}
			FString Remainder(VersePath.RightChop(TrimVersePathEnd(Root.VersePath).Len()));
			Remainder.TrimCharInline(TEXT('/'), nullptr);
			FString Folder = Private::FindFolderBelowRoot(Root.DirPath, Remainder, DirectoryExists);
			if (Folder.IsEmpty())
			{
				continue;
			}
			// A folder of a read-only root stays read-only when an editable root holds the same folder, such as a package inside another one.
			// Two paths of one folder through a link on disk stay two folders here, and CheckDiskEdit refuses a link in a package or a plugin
			if (FVerseModuleFolder* Listed = Folders.FindByPredicate([&Folder](const FVerseModuleFolder& Candidate) { return IsSameFolder(Candidate.Folder, Folder); }))
			{
				if (Root.bIsReadOnly)
				{
					Listed->Root = &Root;
				}
				continue;
			}
			Folders.Add({ .Folder = MoveTemp(Folder), .Root = &Root });
		}
		return Folders;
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
			return FindModuleFolder(Source.FolderVersePath, Source.bIsVirtualModule ? Plugins : Packages, &DirectoryExistsInCase);
		}

		const FAssetDataColumn_Experimental* AssetData =
			Storage.IsRowAssigned(Source.AssetRow) ? Storage.GetColumn<FAssetDataColumn_Experimental>(Source.AssetRow) : nullptr;
		return AssetData ? FindAssetFileOnDisk(AssetData->AssetData) : FString();
	}

	FString FindAssetFileOnDisk(const FAssetData& Asset)
	{
		// The Content Browser shows no file entry for a cooked package, as its file is a cooked copy
		FPackagePath PackagePath;
		if (Asset.HasAnyPackageFlags(PKG_Cooked | PKG_FilterEditorOnly)
			|| !FPackagePath::TryFromMountedName(Asset.PackageName.ToString(), PackagePath)
			|| !FPackageName::DoesPackageExist(PackagePath, &PackagePath))
		{
			return FString();
		}
		// The asset registry answers DoesPackageExist, and it learns of a file deleted outside the editor only later
		const FString Filename = FPaths::ConvertRelativePathToFull(PackagePath.GetLocalFullPath());
		return FPaths::FileExists(Filename) ? Filename : FString();
	}
} // namespace VerseContentBrowser

#undef LOCTEXT_NAMESPACE
