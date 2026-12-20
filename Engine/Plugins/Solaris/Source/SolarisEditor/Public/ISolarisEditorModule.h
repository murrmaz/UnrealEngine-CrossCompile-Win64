// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"
#include "SolBuildResults.h"
#include "IVersaTilesIde.h"
#include "uLang/VerseLocalizationGen.h"
#include "uLang/SourceProject/VerseVersion.h"
#include "VerseEditorOpenResult.h"
#include "VerseWorkspaceFolder.h"

class IPlugin;
class IVerseEditorAccessor;
class SVerseExplorer;
class UVerseClass;

/**
 * The Verse project the editor has open, as set by the host that manages projects (e.g. the UEFN project manager).
 * Engine code uses this to make per-project decisions without depending on the host's project system.
 */
struct FVerseEditorProjectInfo
{
	/** Name of the Verse project. Empty means the Verse project associated with the uproject. */
	FString Name;

	/**
	 * Effective Verse language version of the project. Compare against the feature constants in Verse::Version.
	 * Versions are authored per plugin; the host decides how to fold them into one (UEFN uses the minimum).
	 */
	uint32 VerseVersion = Verse::Version::Default;

	/**
	 * Verse path of the project's root plugin, used to filter the digests written for the project.
	 * If empty, digests are filtered as if by a blank Verse path, leaving only definitions accessible from anywhere.
	 */
	FString VersePath;

	// Case-sensitive, unlike FString's operator==, so a rename that only changes case still counts as a change
	bool operator==(const FVerseEditorProjectInfo& Other) const
	{
		return Name.Equals(Other.Name, ESearchCase::CaseSensitive)
			&& VerseVersion == Other.VerseVersion
			&& VersePath.Equals(Other.VersePath, ESearchCase::CaseSensitive);
	}
};

class ISolarisEditorModule : public IModuleInterface
{
public:

	static inline ISolarisEditorModule& Get()
	{
		return FModuleManager::LoadModuleChecked<ISolarisEditorModule>("SolarisEditor");
	}

	static inline bool IsModuleLoaded()
	{
		return FModuleManager::Get().IsModuleLoaded("SolarisEditor");
	}

	/**
	 * Tell the editor's Verse compiler to switch to the given Verse project, and make it the project reported by
	 * GetCurrentProject. Hosts call this again when a project setting such as the Verse version changes.
	 * OnCurrentProjectChanged is broadcast only if ProjectInfo differs from the current project.
	 * @note if ProjectInfo.Name is empty, it switches to the Verse project associated with the uproject
	 */
	virtual void SetCurrentProject(const FVerseEditorProjectInfo& ProjectInfo) = 0;

	/** Switch to the named Verse project, with the default Verse version. */
	void SetCurrentProject(const FString& ProjectName)
	{
		FVerseEditorProjectInfo ProjectInfo;
		ProjectInfo.Name = ProjectName;
		SetCurrentProject(ProjectInfo);
	}

	/** The Verse project last passed to SetCurrentProject. */
	virtual const FVerseEditorProjectInfo& GetCurrentProject() const = 0;

	DECLARE_MULTICAST_DELEGATE_OneParam(FOnCurrentProjectChanged, const FVerseEditorProjectInfo& /*ProjectInfo*/);
	/** Broadcast after SetCurrentProject changes the current project, including only its Verse version changing. */
	virtual FOnCurrentProjectChanged& OnCurrentProjectChanged() = 0;

	/**
	 * Update the Verse IDE
	 * @param ProjectName Name of the Verse project the IDE must 
	 * @param ProjectContentDirs Working directories in which Verse files can be edited
	 */
	virtual void UpdateVerseIde(const FString& ProjectName, TArray<uLang::CUTF8String> ProjectContentDirs) = 0;

	/**
	* Gets the current Verse project name for the editor's Verse compiler
	*/
	virtual FString GetProjectName() const = 0;

	/**
	 * Get the current Verse project file path for the editor's Verse compiler
	 */
	virtual uLang::CUTF8String GetProjectFilePath() const = 0;

	/**
	* Gets the working directories for the current Verse project
	* @note the first entry is the content directory of the root module of the project (if any)
	*/
	virtual TConstArrayView<uLang::CUTF8String> GetProjectContentDirs() const = 0;

	/**
	* Absolute path the editor will write the VS Code workspace file to
	*/
	virtual FString GetVSCodeWorkspaceFilePath() const = 0;

	/**
	* Inform Solaris editor that restrictive mode is enabled/disabled
	*/
	virtual void SetVKRestrictiveModeEnabled(bool bEnabled) = 0;
	virtual bool GetVKRestrictiveModeEnabled() const = 0;

	/**
	 * Tell the editor module about the current permission roles the user has access to, and allow queries against them.
	 */
	virtual void SetValidPermissionRoles(TSet<FString> PermissionRoles) = 0;
	virtual TSet<FString> GetValidPermissionRoles() const = 0;

	/**
	* Tell the editor module if the user has Epic developer permission, and allow to ask the question if the user has such permission.
	*/
	virtual void SetHasEpicDeveloperPermission(const bool bHasPermission) = 0;
	virtual bool GetHasEpicDeveloperPermission() const = 0;

	/**
	 * Open a verse file in the user's preferred Verse editor (see IVerseEditorAccessor)
	 */
	virtual bool EditVerseFile(const FString& InFilePath, const int32 InLine = 0, const int32 InCharacter = 0) const = 0;

	/**
	 * Open verse files in the VSCode editor for a 2 way diff
	 */
	virtual bool DiffVerseFilesInVSCode(const FString& InFilePathA, const FString& InFilePathB) const = 0;

	/**
	 * Open a verse file in the VSCode editor for a 3 way merge
	 */
	virtual bool MergeVerseFileInVSCode(const FString& InFilePath, const FString& InBasePath, const FString& InMinePath, const FString& InTheirsPath) const = 0;
	
	/**
	* Attempts to open the current project's vscode workspace file
	*/
	virtual bool OpenCurrentVSCodeWorkspace() const = 0;

	/** 
	 * Opens a new `SDockTab` with Visual Verse that has the current project loaded.
	 * 
	 * @param OwnerWindow 	The window to parent the new tab to.
	 * @param bSuccess 	This will be set to `true` if Visual Verse was loaded successfully, `false` otherwise.
	 * @param InDisplayType   Set how this visual verse tab should configure itself
	 * 
	 * @return 			The new `SDockTab` object with the Visual Verse IDE in it.
	 */
	virtual TSharedRef<SDockTab> OpenVisualVerseTab(const TSharedPtr<SWindow> OwnerWindow, bool &bSuccess, uLang::EVersaTilesIdeLayout InDisplayType) = 0;

	/** 
	 * If the Visual Verse IDE is currently open, returns a shared pointer to it.
	 * 
	 * @return 	A shared pointer to the Visual Verse top-level IDE window if it is valid, or a `nullptr` otherwise.
	 */
	virtual TSharedPtr<IVersaTilesIde> GetVisualVerseIDE() = 0;

	/**
	 * Creates a Verse Explorer widget for the current Verse project and registers it to receive
	 * project and workspace folder updates for as long as the caller keeps it alive.
	 *
	 * @return 	A new Verse Explorer widget.
	 */
	virtual TSharedRef<SVerseExplorer> CreateVerseExplorer() = 0;

	/**
	 * Get a path to Visual Studio Code's `code` executable if an existing installation of VS Code is present on the current machine.
	 *
	 * @param bOutIsUserInstall			If the VS Code installation is installed only for the current user and not all users,
	 *									this will be set to `true`. Can be set to `nullptr` if this information is not needed.
	 *
	 * @return							The full file path of the `code` executable if VS Code is determined to be instaslled,
	 * 								or else an empty string if an existing VS Code installation cannot be found.
	 */
	virtual FString GetVSCodeExecutablePath(bool* bOutIsUserInstall = nullptr) const = 0;
	virtual FString GetVPLExecutablePath() const = 0;

	/**
	 * Attempts to find a given UVerseClass within the current project and open its definition in VSCode.
	 */
	virtual void OpenVerseClassInCurrentProject(const UClass* VerseClass) const = 0;
	virtual bool CanOpenVerseClassInCurrentProject(const UClass* VerseClass) const = 0;

	/**
	* Localization information 
	*/
	virtual const uLang::TArray<uLang::FSolLocalizationInfo>* GetLocalizationInfo(const uLang::CUTF8String& Name) = 0;

	/**
	* String information 
	*/
	virtual const uLang::TArray<uLang::FSolLocalizationInfo>* GetStringInfo(const uLang::CUTF8String& Name) = 0;

	enum class EBuildScriptsInstigator : uint8
	{
		/** This call to BuildScripts was instigated for reasons not under control of the user, eg, making sure Verse is up-to-date before validation */
		Unspecified,
		/** This call to BuildScripts was explicitly instigated by the user, eg, via the UI or a hotkey command */
		User,
		/** As User, but instigated in response to saving an asset from an asset editor instead of direct compile request */
		UserAssetEditorSave,
		/** This call to BuildScripts was instigated by a script (Python, an AI tool): outdated classes dialog is skipped, but progress is still shown if the Editor UI is visible */
		Unattended,
	};

	/** Whether the instigator represents a user-initiated build, as opposed to a background or automated one. */
	static bool IsUserInitiated(const EBuildScriptsInstigator BuildInstigator)
	{
		return BuildInstigator == EBuildScriptsInstigator::User || BuildInstigator == EBuildScriptsInstigator::UserAssetEditorSave;
	}

	/** Whether the instigator represents a build no one can answer a prompt for, such as one requested by Python or an AI tool. */
	static bool IsUnattended(const EBuildScriptsInstigator BuildInstigator)
	{
		return BuildInstigator == EBuildScriptsInstigator::Unattended;
	}

	/**
	 * Builds Verse scripts.  References to outdated classes are also removed.
	 * 
	 * @return true if the build succeeded.
	 */
	virtual bool BuildScripts(const EBuildScriptsInstigator BuildInstigator = EBuildScriptsInstigator::Unspecified) = 0;

	/**
	 * Builds Verse scripts.  References to outdated classes are also removed.
	 *
	 * @return The results of the final pass, or null when building is not allowed.
	 */
	virtual TSharedPtr<FSolBuildResults> BuildScriptsWithResults(const EBuildScriptsInstigator BuildInstigator = EBuildScriptsInstigator::Unspecified) = 0;

	/**
	 * Get the last instigator that was used by a call to BuildScripts.
	 */
	virtual EBuildScriptsInstigator GetLastBuildScriptsInstigator() const = 0;

	/**
	 * Gets the folders of the current Verse workspace, as the Verse Explorer presents them
	 * @note the project's content directories come first; empty until a build has written the project files
	 */
	virtual TArray<FVerseWorkspaceFolder> GetWorkspaceFolders() const = 0;

	/**
	 * Builds Assets digest.
	 *
	 * @return true if the build succeeded.
	 */
	virtual bool BuildAssetsDigest() = 0;

	/**
	 * Defers content browser Verse class alias rebuilds (e.g. while unloading many plugins at once) until the matching
	 * ResumeVerseClassContentBrowserAliasRebuilds. Calls may nest; a single rebuild runs on the final resume if any were requested.
	 */
	virtual void SuspendVerseClassContentBrowserAliasRebuilds() = 0;
	virtual void ResumeVerseClassContentBrowserAliasRebuilds() = 0;

	DECLARE_MULTICAST_DELEGATE(FPreBuildScriptsEvent)
	virtual FPreBuildScriptsEvent& OnPreBuildScripts() = 0;

	DECLARE_MULTICAST_DELEGATE(FOnBuildScriptsButtonPressed)
	virtual FOnBuildScriptsButtonPressed& OnBuildScriptsButtonPressed() = 0;

	/** Every registered Verse editor (see IVerseEditorAccessor), in registration order. */
	virtual TArray<IVerseEditorAccessor*> GetVerseEditorAccessors() const = 0;

	/**
	 * The editor EditVerseFile would use right now: the preferred one (Editor Preferences > Content Editors > Verse)
	 * if it is registered and available, otherwise the default.
	 */
	virtual IVerseEditorAccessor* GetActiveVerseEditorAccessor() const = 0;

	/**
	 * Select the preferred Verse editor by IVerseEditorAccessor::GetFName() and save the setting.
	 * NAME_None selects the default. Returns false, changing nothing, if no registered editor has that name.
	 */
	virtual bool SetPreferredVerseEditor(FName EditorId) = 0;

	/** Outcome of the most recent EditVerseFile call. */
	virtual FVerseEditorOpenResult GetLastVerseFileOpenResult() const = 0;

	UE_DEPRECATED(5.5, "Use UpdateVerseIde instead.")
	SOLARISEDITOR_API void UpdateVisualVerseProjectContentPath(const FString& VerseContentPath, const FString& ProjectName);
};
