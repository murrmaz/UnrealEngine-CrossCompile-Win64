// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseNewFileMenu.h"

#include "VerseContentBrowserStyle.h"
#include "VerseContentSource.h"

#include "Algo/AllOf.h"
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

		/** Whether Path is Prefix or below it. Verse paths ignore the case of their domain only */
		static bool IsAtOrBelowVersePath(FStringView Path, FStringView Prefix)
		{
			Prefix.TrimEndInline();
			if (Prefix.EndsWith(TEXT('/')))
			{
				Prefix.LeftChopInline(1);
			}
			if (Prefix.IsEmpty() || Path.Len() < Prefix.Len() || (Path.Len() > Prefix.Len() && Path[Prefix.Len()] != TEXT('/')))
			{
				return false;
			}
			int32 DomainEnd = INDEX_NONE;
			Prefix.RightChop(1).FindChar(TEXT('/'), DomainEnd);
			const int32 DomainLen = DomainEnd == INDEX_NONE ? Prefix.Len() : DomainEnd + 1;
			return Path.Left(DomainLen).Equals(Prefix.Left(DomainLen), ESearchCase::IgnoreCase)
				&& Path.Mid(DomainLen, Prefix.Len() - DomainLen).Equals(Prefix.RightChop(DomainLen), ESearchCase::CaseSensitive);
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

		static void CreateVerseFile(const FNewVerseFileTarget& Target, const FString& FileContent, const FString& Name)
		{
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

	FNewVerseFileTarget ResolveNewVerseFileTarget(FStringView VersePath, TConstArrayView<FVersePackagePath> Packages,
		TFunctionRef<bool(const FString& Directory)> DirectoryExists)
	{
		FNewVerseFileTarget Target{ .VersePath = FString(VersePath) };

		const FVersePackagePath* Package = nullptr;
		for (const FVersePackagePath& Candidate : Packages)
		{
			if (Private::IsAtOrBelowVersePath(VersePath, Candidate.VersePath)
				&& (!Package || Candidate.VersePath.Len() > Package->VersePath.Len()))
			{
				Package = &Candidate;
			}
		}
		if (!Package)
		{
			Target.Reason = LOCTEXT("NoPackage", "No Verse package holds this module.");
			return Target;
		}
		if (Package->bIsReadOnly)
		{
			Target.Reason = LOCTEXT("ReadOnlyPackage", "The code of this module can't be edited.");
			return Target;
		}
		if (Package->DirPath.IsEmpty())
		{
			Target.Reason = LOCTEXT("NoPackageFolder", "The Verse package of this module has no folder.");
			return Target;
		}

		FStringView PackageVersePath = Package->VersePath;
		PackageVersePath.TrimEndInline();
		if (PackageVersePath.EndsWith(TEXT('/')))
		{
			PackageVersePath.LeftChopInline(1);
		}
		FString Remainder(VersePath.RightChop(PackageVersePath.Len()));
		Remainder.TrimCharInline(TEXT('/'), nullptr);
		FString Directory = Remainder.IsEmpty() ? Package->DirPath : FPaths::Combine(Package->DirPath, Remainder);
		FPaths::NormalizeDirectoryName(Directory);
		if (!DirectoryExists(Directory))
		{
			Target.Reason = LOCTEXT("NoModuleFolder", "This module has no folder of its own: a Verse file defines it.");
			return Target;
		}
		Target.Directory = MoveTemp(Directory);
		return Target;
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
		Sources.DirectoryExists = [](const FString& Directory)
		{
			return IFileManager::Get().DirectoryExists(*Directory);
		};
		Sources.FileExists = [](const FString& FilePath)
		{
			return IFileManager::Get().FileExists(*FilePath);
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

		const TFunction<bool(const FString&)> DirectoryExists = Sources.DirectoryExists
			? Sources.DirectoryExists
			: TFunction<bool(const FString&)>([](const FString&) { return false; });
		const FNewVerseFileTarget Target = ResolveNewVerseFileTarget(VersePath, Sources.Packages, DirectoryExists);
		const bool bCanCreate = !Target.Directory.IsEmpty() && BeginNewItem;
		// A file of the module, with any case, as the file system of Windows
		const TFunction<bool(const FString&)> IsTaken = [Directory = Target.Directory, FileExists = Sources.FileExists](const FString& Name)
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
					FExecuteAction::CreateLambda([Target, Template, TemplateText, Icon, IsTaken, BeginNewItem]()
					{
						UE::Editor::ContentBrowser::FNewItemRequest Request;
						Request.DefaultName = MakeNewVerseFileDefaultName(Template, IsTaken);
						Request.Icon = Icon;
						Request.VerifyName = [IsTaken](const FString& Name, FText& OutError)
						{
							return VerifyNewVerseFileName(Name, IsTaken, OutError);
						};
						Request.Create = [Target, Descriptor = Template.Descriptor, TemplateText](const FString& Name)
						{
							Private::CreateVerseFile(Target, FillVerseTemplate(TemplateText, Descriptor, Name), Name);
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
				// The current folder comes first. The root, "/", resolves to no package, so its entries are disabled
				const FString VersePath = Context->CurrentFolders.IsEmpty()
					? FString(TEXT("/"))
					: UE::Editor::DataStorage::GetVersePathStringForRow(*Storage, Context->CurrentFolders[0]).GetValueOr(FString(TEXT("/")));
				AddNewVerseFileEntries(*InMenu, VersePath, Context->BeginNewItem);
			}));
		}
		return AddNewMenuName;
	}
} // namespace VerseContentBrowser

#undef LOCTEXT_NAMESPACE
