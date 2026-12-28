// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "Internationalization/Text.h"
#include "Misc/Optional.h"
#include "SolarisEditorUtils.h"
#include "Templates/Function.h"
#include "Textures/SlateIcon.h"
#include "UObject/NameTypes.h"
#include "VerseReadOnlyDomains.h"

class UToolMenu;

namespace UE::Editor::ContentBrowser
{
	struct FNewItemRequest;
}

namespace VerseContentBrowser
{
	/** Where a new Verse file of a module goes: the folder of the module, or why it can't have one */
	struct FNewVerseFileTarget
	{
		/** The Verse path of the module */
		FString VersePath;

		/** The folder of the module. Empty when the module can't have a new file */
		FString Directory;

		/** Why the module can't have a new file. Empty when Directory is set */
		FText Reason;
	};

	/** The files and folders which decide where a new Verse file goes. An unset function finds nothing */
	struct FNewVerseFileDisk
	{
		/** Returns the name of the last folder of Directory as the disk spells it, or an empty name when Directory does not exist */
		TFunction<FString(const FString& Directory)> FindFolderNameOnDisk;
		TFunction<bool(const FString& FilePath)> FileExists;
		/** Returns whether the package in the folder PackageDir holds a legacy .vmodule file */
		TFunction<bool(const FString& PackageDir)> HasModuleFiles;
	};

	/** What the Create entries list and where they write. Gathered from the editor, or set by a test */
	struct FNewVerseFileSources
	{
		TArray<FVerseTemplateItem> Templates;
		TArray<FVersePackagePath> Packages;
		/** The plugins which can hold Verse code, with a package or not */
		TArray<FVersePackagePath> Plugins;
		FNewVerseFileDisk Disk;
		TFunction<FString(const FString& FilePath)> LoadText;
	};

	/**
	 * Whether a template is for any Verse project, not for Fortnite: its file is under EngineDir and its text has no /Fortnite.com
	 * path
	 */
	bool IsGenericVerseTemplate(FStringView TemplateFilePath, FStringView TemplateText, FStringView EngineDir);

	/**
	 * The folder of the module at VersePath: the folder of the editable package with the deepest Verse path at or above it, followed
	 * by the rest of VersePath, made by the new file when it does not exist. A domain above the packages has no folder, and neither has
	 * a module whose folder the disk holds in another case or as a file, or a module of a package with a legacy .vmodule file. Verse
	 * paths ignore the case of the domain only, as FVersePath::Compare
	 */
	FNewVerseFileTarget ResolveNewVerseFileTarget(FStringView VersePath, TConstArrayView<FVersePackagePath> Packages, const FNewVerseFileDisk& Disk);

	/**
	 * The name of the supertype of the first class the template text defines, such as "component" for
	 * "my_component := class<final_super>(component):". None when it defines no class with a supertype
	 */
	FName FindTemplateSuperName(FStringView TemplateText);

	/**
	 * The icon the Verse Browser shows for the class a template defines: the ClassIcon.<name> of its supertype, else the Verse icon
	 */
	FSlateIcon GetVerseTemplateIcon(FStringView TemplateText);

	/**
	 * The name a new file of Template starts with: its first replacement token without "_template", such as new_class, followed by a
	 * number while IsTaken returns true for it
	 */
	FString MakeNewVerseFileDefaultName(const FVerseTemplateItem& Template, TFunctionRef<bool(const FString& Name)> IsTaken);

	/** Whether Name can name a new Verse file: a Verse identifier for which IsTaken returns false. OutError says why not */
	bool VerifyNewVerseFileName(const FString& Name, TFunctionRef<bool(const FString& Name)> IsTaken, FText& OutError);

	/**
	 * The text of a new file of a template: its first replacement token replaced by Name, without the Epic copyright and EULA lines
	 * which start the engine's templates, since the file is the user's. The other tokens and comments stay
	 */
	FString FillVerseTemplate(FStringView TemplateText, const FVerseTemplateDescriptor& Descriptor, const FString& Name);

	/** The templates which aren't for Fortnite, the Verse packages, the plugins which can hold Verse code and the file system, or the override of a test */
	FNewVerseFileSources GatherNewVerseFileSources();

	/** Replaces what GatherNewVerseFileSources returns, until reset with an unset value */
	void SetNewVerseFileSourcesForTesting(TOptional<FNewVerseFileSources> Sources);

	/**
	 * Adds the Create section: one entry per template, which calls BeginNewItem for a new item that the user names in the view.
	 * The name writes the file in the folder of the module at VersePath, as the disk holds it at that time, builds Verse and selects the new type. The entries are disabled,
	 * with the reason in their tool tip, when the module can't have a new file. Returns false, with nothing added, when there is no template
	 */
	bool AddNewVerseFileEntries(UToolMenu& Menu, const FString& VersePath,
		TFunction<void(UE::Editor::ContentBrowser::FNewItemRequest Request)> BeginNewItem);

	/**
	 * Registers the Add menu of the Verse Browser, VerseContentBrowser.AddNewMenu, once, and returns its name. Its Create section holds
	 * the entries of AddNewVerseFileEntries for the first current folder of its UContentSourceAddNewMenuContext
	 */
	FName RegisterAddNewMenu();
} // namespace VerseContentBrowser
