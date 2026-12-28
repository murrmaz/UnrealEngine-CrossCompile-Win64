// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseNewFileMenu.h"

#include "VerseAssetUtils.h"
#include "VerseContentBrowserStyle.h"
#include "VerseContentSource.h"

#include "Algo/AllOf.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "ContentBrowserModule.h"
#include "ContentSources/ContentSourceAddNewMenuContext.h"
#include "Containers/Ticker.h"
#include "DataStorage/Features.h"
#include "Editor.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "HAL/FileManager.h"
#include "IContentBrowserSingleton.h"
#include "ISolarisEditorModule.h"
#include "ISolarisModule.h"
#include "Misc/FileHelper.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Internationalization/Regex.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateIconFinder.h"
#include "TedsVersePathRegistry.h"
#include "Textures/SlateIcon.h"
#include "ToolMenu.h"
#include "ToolMenus.h"

#define LOCTEXT_NAMESPACE "VerseNewFileMenu"

namespace VerseContentBrowser
{
	namespace Private
	{
		static TOptional<FNewVerseFileSources>& GetNewVerseFileSourcesOverride()
		{
			static TOptional<FNewVerseFileSources> Override;
			return Override;
		}

		/** The rows of a build come over the next frames, so the selection waits for the type, then falls back to its module */
		static void SelectWhenListed(const FString& TypeVersePath, const FString& ModuleVersePath)
		{
			constexpr double TimeoutSeconds = 10.0;
			const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([TypeVersePath, ModuleVersePath, Deadline](float)
			{
				using namespace UE::Editor::DataStorage;
				ICoreProvider* Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
				if (!Storage)
				{
					return false;
				}
				// An unregistered path resolves to an unset handle
				auto Resolve = [Storage](const FString& VersePath)
				{
					return ResolveVersePathRow(*Storage, VersePath).GetValueOr(FTedsRowHandle{});
				};
				const bool bTimedOut = FPlatformTime::Seconds() > Deadline;
				FTedsRowHandle Row = Resolve(TypeVersePath);
				if (!Storage->IsRowAvailable(Row) && bTimedOut)
				{
					Row = Resolve(ModuleVersePath);
				}
				if (Storage->IsRowAvailable(Row))
				{
					IContentBrowserSingleton& ContentBrowser = FModuleManager::LoadModuleChecked<FContentBrowserModule>(TEXT("ContentBrowser")).Get();
					ContentBrowser.SyncBrowserToContentSourceRows(FVerseContentSource::ContentSourceName, { Row });
					return false;
				}
				return !bTimedOut;
			}), 0.25f);
		}

		/** Where a new Verse file of the module at VersePath goes in the packages and the plugins of Sources */
		static FNewVerseFileTarget ResolveNewVerseFileTargetInSources(FStringView VersePath, const FNewVerseFileSources& Sources)
		{
			TArray<FVersePackagePath> Packages = Sources.Packages;
			Packages.Append(FindVersePluginsWithNoPackage(Sources.Packages, Sources.Plugins));
			return ResolveNewVerseFileTarget(VersePath, Packages, Sources.Disk);
		}

		static void CreateVerseFile(const FString& VersePath, const FString& FileContent, const FString& Name)
		{
			// Resolved again, as a sync can add a folder of another case while the user names the file. The save follows at once, and the
			// file system has no lock which closes the short gap between the two
			const FNewVerseFileTarget Target = ResolveNewVerseFileTargetInSources(VersePath, GatherNewVerseFileSources());
			if (Target.Directory.IsEmpty())
			{
				FMessageDialog::Open(EAppMsgType::Ok, Target.Reason, LOCTEXT("CreateFailedTitle", "Can't Create the Verse File"));
				return;
			}
			FString CreatedFilePath;
			if (!FSolarisEditorUtils::SaveVerseFileToDisk(*Target.Directory, *Name, *FileContent, CreatedFilePath))
			{
				return;
			}

			// The Solaris editor refreshes its packages on a later tick, which the build must not wait for
			ISolarisModule::Get().InvalidateCachedAllVersePackages();
			// As the Build Verse command, no build while playing or simulating
			if (GEditor && (GEditor->PlayWorld || GEditor->bIsSimulatingInEditor))
			{
				return;
			}
			ISolarisEditorModule::Get().BuildScripts(ISolarisEditorModule::EBuildScriptsInstigator::User);

			// The first replacement of a template, which names the file, names its type
			SelectWhenListed(Target.VersePath / Name, Target.VersePath);
		}

		/** Where a new Verse file of the module at VersePath goes in Package, which holds the module */
		static FNewVerseFileTarget ResolveNewVerseFileTargetInPackage(FStringView VersePath, const FVersePackagePath& Package, const FNewVerseFileDisk& Disk)
		{
			FNewVerseFileTarget Target{ .VersePath = FString(VersePath) };
			if (Package.bIsReadOnly)
			{
				Target.Reason = LOCTEXT("ReadOnlyPackage", "The code of this module can't be edited.");
				return Target;
			}
			if (Package.DirPath.IsEmpty())
			{
				Target.Reason = LOCTEXT("NoPackageFolder", "The Verse package of this module has no folder.");
				return Target;
			}
			// The compiler gives a legacy .vmodule file the module of its folder, renamed, with the files of the folders below it, so
			// the folders of the package no longer tell its modules
			if (Disk.HasModuleFiles && Disk.HasModuleFiles(Package.DirPath))
			{
				Target.Reason = LOCTEXT("LegacyModuleFiles", "The Verse package of this module has legacy .vmodule files, which can rename its modules.");
				return Target;
			}

			FStringView PackageVersePath = Package.VersePath;
			PackageVersePath.TrimEndInline();
			if (PackageVersePath.EndsWith(TEXT('/')))
			{
				PackageVersePath.LeftChopInline(1);
			}
			FString Remainder(VersePath.RightChop(PackageVersePath.Len()));
			Remainder.TrimCharInline(TEXT('/'), nullptr);
			FString Directory = Package.DirPath;
			FPaths::NormalizeDirectoryName(Directory);
			// A module which a Verse file defines, such as M := module{}, has no folder. The compiler joins a folder of the same name to that
			// module, so the new file goes to a new folder. The disk of Windows ignores case, so a folder m of the module m would also take
			// the file of a module M
			TArray<FString> ModuleNames;
			Remainder.ParseIntoArray(ModuleNames, TEXT("/"));
			for (const FString& ModuleName : ModuleNames)
			{
				Directory = FPaths::Combine(Directory, ModuleName);
				const FString FolderName = Disk.FindFolderNameOnDisk ? Disk.FindFolderNameOnDisk(Directory) : FString();
				if (!FolderName.IsEmpty() && !FolderName.Equals(ModuleName, ESearchCase::CaseSensitive))
				{
					Target.Reason = FText::Format(LOCTEXT("FolderOfOtherCase", "The folder {0} of another module differs from this module only in case. The disk ignores case, so a new file would go to that module."),
						FText::FromString(FolderName));
					return Target;
				}
				if (FolderName.IsEmpty() && Disk.FileExists && Disk.FileExists(Directory))
				{
					Target.Reason = FText::Format(LOCTEXT("FileInPlaceOfFolder", "A file named {0} is where the folder of this module must go."),
						FText::FromString(FPaths::GetCleanFilename(Directory)));
					return Target;
				}
			}
			Target.Directory = MoveTemp(Directory);
			return Target;
		}
	} // namespace Private

	bool IsGenericVerseTemplate(FStringView TemplateFilePath, FStringView TemplateText, FStringView EngineDir)
	{
		const FString FullTemplatePath = FPaths::ConvertRelativePathToFull(FString(TemplateFilePath));
		const FString FullEngineDir = FPaths::ConvertRelativePathToFull(FString(EngineDir));
		return FPaths::IsUnderDirectory(FullTemplatePath, FullEngineDir)
			&& !FString(TemplateText).Contains(TEXT("/Fortnite.com"), ESearchCase::IgnoreCase);
	}

	FName FindTemplateSuperName(FStringView TemplateText)
	{
		// The parenthesized supertype list after "class" and its specifiers; a qualified name such as (/Verse.org/SceneGraph:)component
		// keeps its last identifier
		const FRegexPattern Pattern(TEXT(":=\\s*class\\s*(?:<[^>]*>\\s*)*\\(([^\\n]*)\\)\\s*:"));
		FRegexMatcher Matcher(Pattern, FString(TemplateText));
		if (!Matcher.FindNext())
		{
			return NAME_None;
		}
		const FString Supers = Matcher.GetCaptureGroup(1);
		int32 End = Supers.Len();
		while (End > 0 && !(FChar::IsAlnum(Supers[End - 1]) || Supers[End - 1] == TEXT('_')))
		{
			--End;
		}
		int32 Start = End;
		while (Start > 0 && (FChar::IsAlnum(Supers[Start - 1]) || Supers[Start - 1] == TEXT('_')))
		{
			--Start;
		}
		// The first supertype only, before any comma
		int32 Comma = INDEX_NONE;
		if (Supers.FindChar(TEXT(','), Comma))
		{
			return FindTemplateSuperName(FString::Printf(TEXT(":= class(%s):"), *Supers.Left(Comma)));
		}
		return Start < End ? FName(Supers.Mid(Start, End - Start)) : NAME_None;
	}

	FSlateIcon GetVerseTemplateIcon(FStringView TemplateText)
	{
		// As the Verse Browser finds the icon of a class row, by the Verse name of its super
		const FName SuperName = FindTemplateSuperName(TemplateText);
		if (!SuperName.IsNone())
		{
			const FSlateIcon ClassIcon = FSlateIconFinder::FindIcon(FName(TEXT("ClassIcon.") + SuperName.ToString()));
			if (ClassIcon.GetOptionalIcon())
			{
				return ClassIcon;
			}
		}
		return FSlateIcon(FVerseContentBrowserStyle::GetVerseContentBrowserStyleSetName(), FVerseContentBrowserStyle::VerseIcon);
	}

	FNewVerseFileTarget ResolveNewVerseFileTarget(FStringView VersePath, TConstArrayView<FVersePackagePath> Packages, const FNewVerseFileDisk& Disk)
	{
		auto GetVersePathLength = [](FStringView Path)
		{
			Path.TrimEndInline();
			return Path.EndsWith(TEXT('/')) ? Path.Len() - 1 : Path.Len();
		};
		// Plugins can share a Verse path, and the folder of the module can be in any of them
		TArray<const FVersePackagePath*, TInlineAllocator<1>> DeepestPackages;
		int32 DeepestLength = INDEX_NONE;
		for (const FVersePackagePath& Candidate : Packages)
		{
			if (!IsAtOrBelowVersePath(VersePath, Candidate.VersePath))
			{
				continue;
			}
			const int32 Length = GetVersePathLength(Candidate.VersePath);
			if (Length > DeepestLength)
			{
				DeepestPackages.Reset();
				DeepestLength = Length;
			}
			if (Length == DeepestLength)
			{
				DeepestPackages.Add(&Candidate);
			}
		}
		if (DeepestPackages.IsEmpty())
		{
			return { .VersePath = FString(VersePath), .Reason = LOCTEXT("NoPackage", "No Verse package holds this module.") };
		}
		// The first package with the folder of the module, else the first which can take a new file
		TOptional<FNewVerseFileTarget> Fallback;
		for (const FVersePackagePath* Package : DeepestPackages)
		{
			FNewVerseFileTarget Target = Private::ResolveNewVerseFileTargetInPackage(VersePath, *Package, Disk);
			if (!Target.Directory.IsEmpty() && Disk.FindFolderNameOnDisk && !Disk.FindFolderNameOnDisk(Target.Directory).IsEmpty())
			{
				return Target;
			}
			if (!Fallback || (Fallback->Directory.IsEmpty() && !Target.Directory.IsEmpty()))
			{
				Fallback = MoveTemp(Target);
			}
		}
		return Fallback.GetValue();
	}

	FString MakeNewVerseFileDefaultName(const FVerseTemplateItem& Template, TFunctionRef<bool(const FString& Name)> IsTaken)
	{
		FString BaseName = Template.Descriptor.Replacements.IsEmpty()
			? FPaths::GetBaseFilename(Template.TemplateFilePath)
			: Template.Descriptor.Replacements[0].Token;
		BaseName.RemoveFromEnd(TEXT("_template"));
		if (BaseName.IsEmpty())
		{
			BaseName = TEXT("new_file");
		}
		FString Name = BaseName;
		for (int32 Suffix = 1; IsTaken(Name) && Suffix < 1000; ++Suffix)
		{
			Name = FString::Printf(TEXT("%s%d"), *BaseName, Suffix);
		}
		return Name;
	}

	bool VerifyNewVerseFileName(const FString& Name, TFunctionRef<bool(const FString& Name)> IsTaken, FText& OutError)
	{
		auto IsIdentifierChar = [](TCHAR Char)
		{
			return FChar::IsAlpha(Char) || FChar::IsDigit(Char) || Char == TEXT('_');
		};
		// The 7-bit identifiers of Verse, which name the file and its type
		const bool bIsIdentifier = !Name.IsEmpty()
			&& !FChar::IsDigit(Name[0])
			&& Algo::AllOf(Name, [&IsIdentifierChar](TCHAR Char) { return Char < 128 && IsIdentifierChar(Char); });
		if (!bIsIdentifier)
		{
			OutError = LOCTEXT("InvalidName", "Use letters, digits and underscores, starting with a letter or an underscore.");
			return false;
		}
		if (IsTaken(Name))
		{
			OutError = LOCTEXT("TakenName", "A Verse file with this name is already in this module.");
			return false;
		}
		OutError = FText::GetEmpty();
		return true;
	}

	FString FillVerseTemplate(FStringView TemplateText, const FVerseTemplateDescriptor& Descriptor, const FString& Name)
	{
		// The header lines of the engine's files, only at the start, then the blank line after them
		static const TCHAR* const HeaderPrefixes[] = {
			TEXT("# Copyright Epic Games, Inc."),
			TEXT("# Use of this file is governed by the Unreal Engine End User License Agreement") };
		bool bHasHeader = false;
		for (bool bFoundLine = true; bFoundLine;)
		{
			bFoundLine = false;
			for (const TCHAR* Prefix : HeaderPrefixes)
			{
				if (TemplateText.StartsWith(Prefix, ESearchCase::CaseSensitive))
				{
					int32 LineEnd = INDEX_NONE;
					TemplateText = TemplateText.FindChar(TEXT('\n'), LineEnd) ? TemplateText.RightChop(LineEnd + 1) : FStringView();
					bFoundLine = bHasHeader = true;
				}
			}
		}
		if (bHasHeader)
		{
			if (TemplateText.StartsWith(TEXT("\r\n")))
			{
				TemplateText.RightChopInline(2);
			}
			else if (TemplateText.StartsWith(TEXT('\n')))
			{
				TemplateText.RightChopInline(1);
			}
		}

		FString Text(TemplateText);
		if (!Descriptor.Replacements.IsEmpty() && !Descriptor.Replacements[0].Token.IsEmpty())
		{
			Text.ReplaceInline(*Descriptor.Replacements[0].Token, *Name, ESearchCase::CaseSensitive);
		}
		return Text;
	}

	FNewVerseFileSources GatherNewVerseFileSources()
	{
		if (const TOptional<FNewVerseFileSources>& Override = Private::GetNewVerseFileSourcesOverride())
		{
			return Override.GetValue();
		}

		FNewVerseFileSources Sources;
		const FString EngineDir = FPaths::EngineDir();
		for (FVerseTemplateItem& Template : FSolarisEditorUtils::GetAvailableVerseTemplates())
		{
			FString TemplateText;
			if (FFileHelper::LoadFileToString(TemplateText, *Template.TemplateFilePath) && IsGenericVerseTemplate(Template.TemplateFilePath, TemplateText, EngineDir))
			{
				Sources.Templates.Add(MoveTemp(Template));
			}
		}
		Sources.Packages = FindVersePackagePaths();
		Sources.Plugins = FindVerseCodePluginPaths();
		Sources.Disk.FindFolderNameOnDisk = [](const FString& Directory)
		{
			// The list of the parent folder, as GetFilenameOnDisk gives the case of the disk on Windows only. A disk which ignores case
			// finds Directory in any case, and a disk with case can hold both cases
			FString FolderName;
			if (IFileManager::Get().DirectoryExists(*Directory))
			{
				const FString Name = FPaths::GetCleanFilename(Directory);
				IFileManager::Get().IterateDirectory(*FPaths::GetPath(Directory), [&Name, &FolderName](const TCHAR* Path, bool bIsDirectory)
				{
					const FString EntryName = FPaths::GetCleanFilename(Path);
					if (bIsDirectory && EntryName.Equals(Name, ESearchCase::IgnoreCase))
					{
						FolderName = EntryName;
					}
					return !FolderName.Equals(Name, ESearchCase::CaseSensitive);
				});
			}
			return FolderName;
		};
		Sources.Disk.FileExists = [](const FString& FilePath)
		{
			return IFileManager::Get().FileExists(*FilePath);
		};
		Sources.Disk.HasModuleFiles = [](const FString& PackageDir)
		{
			// The files of the asset registry, which the Verse build compiles for a content package
			FString PackagePath;
			if (!FPackageName::TryConvertFilenameToLongPackageName(PackageDir / TEXT(""), PackagePath))
			{
				return false;
			}
			PackagePath.RemoveFromEnd(TEXT("/"));
			TArray<FName> VerseFiles;
			IAssetRegistry::GetChecked().GetVerseFilesByPath(FName(PackagePath), VerseFiles, /*bRecursive*/ true);
			return VerseFiles.ContainsByPredicate([](FName VerseFile) { return VerseFile.ToString().EndsWith(TEXT(".vmodule")); });
		};
		Sources.LoadText = [](const FString& FilePath)
		{
			FString Text;
			FFileHelper::LoadFileToString(Text, *FilePath);
			return Text;
		};
		return Sources;
	}

	void SetNewVerseFileSourcesForTesting(TOptional<FNewVerseFileSources> Sources)
	{
		Private::GetNewVerseFileSourcesOverride() = MoveTemp(Sources);
	}

	bool AddNewVerseFileEntries(UToolMenu& Menu, const FString& VersePath,
		TFunction<void(UE::Editor::ContentBrowser::FNewItemRequest Request)> BeginNewItem)
	{
		FNewVerseFileSources Sources = GatherNewVerseFileSources();
		if (Sources.Templates.IsEmpty())
		{
			return false;
		}

		const FNewVerseFileTarget Target = Private::ResolveNewVerseFileTargetInSources(VersePath, Sources);
		const bool bCanCreate = !Target.Directory.IsEmpty() && BeginNewItem;
		// A file of the module, with any case, as the file system of Windows
		const TFunction<bool(const FString&)> IsTaken = [Directory = Target.Directory, FileExists = Sources.Disk.FileExists](const FString& Name)
		{
			return FileExists && FileExists(FPaths::Combine(Directory, Name + TEXT(".verse")));
		};

		// As the Create section of the Content Browser's Add menu
		FToolMenuSection& Section = Menu.AddSection("ContentBrowserNewAsset", LOCTEXT("CreateSection", "Create"));
		for (const FVerseTemplateItem& Template : Sources.Templates)
		{
			const FString TemplateText = Sources.LoadText ? Sources.LoadText(Template.TemplateFilePath) : FString();
			const FSlateIcon Icon = GetVerseTemplateIcon(TemplateText);
			Section.AddMenuEntry(
				FName(*FPaths::GetBaseFilename(Template.TemplateFilePath)),
				FText::FromString(Template.Descriptor.Title),
				bCanCreate ? FText::FromString(Template.Descriptor.Description) : Target.Reason,
				Icon,
				FUIAction(
					FExecuteAction::CreateLambda([VersePath, Template, TemplateText, Icon, IsTaken, BeginNewItem]()
					{
						UE::Editor::ContentBrowser::FNewItemRequest Request;
						Request.DefaultName = MakeNewVerseFileDefaultName(Template, IsTaken);
						Request.Icon = Icon;
						Request.VerifyName = [IsTaken](const FString& Name, FText& OutError)
						{
							return VerifyNewVerseFileName(Name, IsTaken, OutError);
						};
						Request.Create = [VersePath, Descriptor = Template.Descriptor, TemplateText](const FString& Name)
						{
							Private::CreateVerseFile(VersePath, FillVerseTemplate(TemplateText, Descriptor, Name), Name);
						};
						BeginNewItem(MoveTemp(Request));
					}),
					FCanExecuteAction::CreateLambda([bCanCreate]() { return bCanCreate; })));
		}
		return true;
	}

	FName RegisterAddNewMenu()
	{
		static const FName AddNewMenuName(TEXT("VerseContentBrowser.AddNewMenu"));
		UToolMenus* ToolMenus = UToolMenus::Get();
		if (!ToolMenus->IsMenuRegistered(AddNewMenuName))
		{
			UToolMenu* Menu = ToolMenus->RegisterMenu(AddNewMenuName);
			Menu->AddDynamicSection("VerseCreate", FNewToolMenuDelegate::CreateLambda([](UToolMenu* InMenu)
			{
				const UContentSourceAddNewMenuContext* Context = InMenu->FindContext<UContentSourceAddNewMenuContext>();
				// Looked up again, as the data storage can shut down before the content source
				UE::Editor::DataStorage::ICoreProvider* Storage =
					UE::Editor::DataStorage::GetMutableDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName);
				if (!Context || !Storage)
				{
					return;
				}
				// The current folder comes first, also a virtual module, where a new Verse file makes the module. The root, "/", resolves to
				// no package, so its entries are disabled
				const FString FolderVersePath = Context->CurrentFolders.IsEmpty() ? FString() : GetItemVersePath(*Storage, Context->CurrentFolders[0]);
				const FString VersePath = FolderVersePath.IsEmpty() ? FString(TEXT("/")) : FolderVersePath;
				AddNewVerseFileEntries(*InMenu, VersePath, Context->BeginNewItem);
			}));
		}
		return AddNewMenuName;
	}
} // namespace VerseContentBrowser

#undef LOCTEXT_NAMESPACE
