// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AutoRTFM.h"
#include "ISolarisEditorModule.h"

#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "PackageTools_Private.h"

#include "ISolarisIde.h"
#include "ISolarisModule.h"
#include "ISolarisRuntime.h"
#include "SolarisEditorStyle.h"
#include "SolarisLoadCompilerModule.h"
#include "SolBuildDiagnostic.h"
#include "SolBuildNotifications.h"
#include "SolBuildResults.h"
#include "SolEditorSettings.h"
#include "SolarisCVars.h"
#include "SolFileSystemBroker.h"

#include "AssetTypeActions_VerseClass.h"
#include "IVersaTilesIde.h"
#include "SVerseTemplateDialog.h"
#include "VerseAssist.h"
#include "VerseClassAliasManager.h"
#include "VerseFileCreationConfig.h"
#include "VerseMathCustomizations.h"
#include "Verse/VerseUObjectBinding.h"
#include "VersePackagePaths.h"
#include "VerseStringCustomizations.h"
#include "VerseTemplateDescriptor.h"
#include "VerseEditorSettings.h"
#include "IVerseEditorAccessor.h"
#include "VerseEditorAccessors.h"
#include "VerseEditorSettingsDetails.h"
#include "Verse/VerseUObjectBinding.h"

#include "uLang/Semantics/SemanticProgram.h"

#include "VerseVM/VVMCVars.h"
#include "VerseVM/VVMInstantiationContext.h"
#include "VerseVM/VVMNames.h"
#include "VerseVM/VVMPackageName.h"
#include "VerseVM/VVMVerseStruct.h"
#include "VerseVM/VVMVerseClass.h"

#include "IAssetTools.h"
#include "AssetToolsModule.h"
#include "AssetTypeCategories.h"
#include "AssetViewUtils.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetRegistry/AssetRegistryModule.h"

#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/Commands.h"
#include "Framework/Docking/LayoutExtender.h"
#include "Framework/MetaData/DriverMetaData.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Framework/Text/SlateHyperlinkRun.h"

#include "HAL/IConsoleManager.h"
#include "VerseIterationScope.h"
#include "HAL/PlatformFile.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "HAL/PlatformProcess.h"

#include "Interfaces/IPluginManager.h"

#include "Internationalization/Internationalization.h"
#include "Internationalization/Regex.h"

#include "ISourceControlWindowsModule.h"

#include "MessageLogModule.h"
#include "IMessageLogListing.h"
#include "Logging/LogMacros.h"
#include "Logging/LogVerbosity.h"
#include "Logging/MessageLog.h"

#include "FileUtilities/ZipArchiveReader.h"
#include "XmlFile.h"
#include "XmlNode.h"

#include "CoreGlobals.h"
#include "Misc/App.h"
#include "Misc/Attribute.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FileHelper.h"
#include "Misc/MessageDialog.h"
#include "Misc/NamePermissionList.h"
#include "Misc/UObjectToken.h"
#include "Misc/PathViews.h"
#include "Misc/ScopeExit.h"

#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"

#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Notifications/SNotificationList.h"

#include "ULangUEUtils.h"
#include "uLangVplModule.h"
#include "uLang/Toolchain/ProgramBuildManager.h"
#include "uLang/SourceProject/SourceProjectWriter.h"
#include "uLang/Digests/DigestSourceMap.h"
#include "uLang/Digests/DigestUtils.h"
#include "VerseDigestSourceMap.h"

#include "UObject/FastReferenceCollector.h"
#include "UObject/InstanceDataObjectUtils.h"
#include "UObject/PropertyBagRepository.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"

#include "ContentBrowserDataMenuContexts.h"
#include "ContentBrowserDataSubsystem.h"
#include "ContentBrowserFileDataCore.h"
#include "ContentBrowserFileDataSource.h"

#include "Async/Async.h"
#include "Containers/Set.h"
#include "Containers/VersePath.h"
#include "Customizations/MathStructCustomizations.h"
#include "Dialog/SMessageDialog.h"
#include "Editor/UnrealEdEngine.h"
#include "Features/IModularFeatures.h"
#include "IContentBrowserDataModule.h"
#include "IPackageAutoSaver.h"
#include "IOutOfDateAssetCompilation.h"
#include "IPIEAuthorizer.h"
#include "ISettingsModule.h"
#include "Kismet2/DebuggerCommands.h"
#include "LevelEditor.h"
#include "SClassViewer.h"
#include "Selection.h"
#include "SpatialVectorCustomization.h"
#include "Styling/AppStyle.h"
#include "TickableEditorObject.h"
#include "ToolMenus.h"
#include "UnrealEdGlobals.h"
#include "Widgets/Text/SRichTextBlock.h"

#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

#include "IVerseWorkflowServerModule.h"
#include "VerseWorkflowProtocol.h"

#include "SVerseExplorer.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#endif

#if !UE_BUILD_SHIPPING
#include "Algo/TopologicalSort.h"
#endif	// !UE_BUILD_SHIPPING

#include "VerseVM/VVMPackageName.h"

#define LOCTEXT_NAMESPACE "SolarisEditor"

DEFINE_LOG_CATEGORY_STATIC(LogSolarisEditor, Log, All);

static bool bBuildStaleVerseBindingsBeforePlay = false;
static FAutoConsoleVariableRef CVarBuildStaleVerseBindingsBeforePlay(TEXT("sol.BuildStaleBindingsBeforePlay"), bBuildStaleVerseBindingsBeforePlay, TEXT("If true, starting play builds Verse first when a Blueprint or asset has changed since Verse code bound to it (verse.UObjectBinding)."));

static bool bUseInsidersVSCodeIfAvailable = false;
static FAutoConsoleVariableRef CVarUseInsidersVSCodeIfAvailable(TEXT("sol.UseInsidersVSCodeIfAvailable"), bUseInsidersVSCodeIfAvailable, TEXT("If `true` and both the production/Insiders' build of VS Code are installed, will favour the Insiders build instead."));

static bool bVerseAssetDigestAutoUpdateEnabled = true;
static FAutoConsoleVariableRef CVarVerseAssetDigestAutoUpdateEnabled(TEXT("Valkyrie.VerseAssetDigestAutoUpdateEnabled"), bVerseAssetDigestAutoUpdateEnabled, TEXT("Auto generate the asset digest when asset files are being manipulated (true/false)"));

static bool bIncludeCDOsInDeadClassesReferenceTraversal = true;
static FAutoConsoleVariableRef CVarIncludeCDOsInDeadClassesReferenceTraversal(TEXT("Valkyrie.IncludeCDOsInDeadClassesReferenceTraversal"), bIncludeCDOsInDeadClassesReferenceTraversal, TEXT("If true we include references to CDOs when warning about references to dead classes."));

static IConsoleVariable* CVarCheckVSCodePrerequisites = IConsoleManager::Get().RegisterConsoleVariable(TEXT("sol.CheckVSCodePrerequisites"), true, TEXT("Enables/disables checking if VS Code is installed and showing the prompt to do so."));

static bool bUseVerseExplorer2 = true;
static FAutoConsoleVariableRef CVarUseVerseExplorer2(TEXT("sol.UseVerseExplorer2"), bUseVerseExplorer2, TEXT("Use the new VerseExplorer v2.0 widget instead of the legacy VersaTilesIde-based explorer."));

static bool bVerseExplorerRebuildOnAction = true;
static FAutoConsoleVariableRef CVarVerseExplorerRebuildOnAction(TEXT("sol.VerseExplorer.RebuildOnAction"), bVerseExplorerRebuildOnAction, TEXT("When Verse files are created, moved or deleted in the Verse Explorer, start a Verse build."));

namespace
{
bool GetUserVSCodeSettingsPath(FString& OutFilePath)
{
	static const FString RoamingSettingsDirectoryPath = FPlatformProcess::GetApplicationSettingsDir(FPlatformProcess::ApplicationSettingsContext{FPlatformProcess::ApplicationSettingsContext::Context::RoamingUser, false /*bIsEpic*/});
	OutFilePath = FString(RoamingSettingsDirectoryPath) + TEXT("Code/User/settings.json");
	return FPaths::FileExists(OutFilePath);
}

/// This represents the context of the VS Code settings being read in.
enum class EVSCodeSettingsType : int8_t
{
	Editor,
	User,
	Workspace
};

/**
 * Determines the appropriate value to use for a VS Code setting.
 *
 * @param InKey 				The setting key to determine the value for.
 * @param InUserSettings 		A shared pointer to the user settings object. Can be `nullptr` if there are no user settings.
 * @param InWorkspaceSettings 	A shared pointer to the workspace settings object. Can be `nullptr` if this does not exist.
 *
 * @return 					The appropriate JSON value object to use. If the default should be used (A.K.A. do not set a value at all), `nullptr` is returned.
 */
TSharedPtr<FJsonValue> DetermineVSCodeSettingValue(const FString& InKey, const TSharedPtr<FJsonObject>& InUserSettings, const TSharedPtr<FJsonObject>& InWorkspaceSettings, const char* InWorkspaceSettingsKey, EVSCodeSettingsType& OutSettingsType)
{
	// We also inspect the VS Code user settings JSON to check and see if they have a setting already set.
	// If so, don't overwrite it for these specific settings. The order of priority here is existing workspace
	// settings, followed by user settings.
	const auto WorkspaceSettingsKey = StringCast<TCHAR>(InWorkspaceSettingsKey);
	if (InWorkspaceSettings.IsValid() && InWorkspaceSettings->HasField(WorkspaceSettingsKey.Get()))
	{
		const TSharedPtr<FJsonObject> WorkspaceSettingsObject = InWorkspaceSettings->GetObjectField(WorkspaceSettingsKey.Get());
		if (WorkspaceSettingsObject->HasField(InKey))
		{
			OutSettingsType = EVSCodeSettingsType::Workspace;
			return WorkspaceSettingsObject->TryGetField(InKey);
		}
	}
	if (InUserSettings.IsValid() && InUserSettings->HasField(InKey))
	{
		OutSettingsType = EVSCodeSettingsType::User;
		return InUserSettings->TryGetField(InKey);
	}

	// If the setting can't be found anywhere, we'll leave the editor to determine the right default value for it.
	OutSettingsType = EVSCodeSettingsType::Editor;
	return nullptr;
}

TArray<uint32> FindRunningVSCodeLSPProcs()
{
#if PLATFORM_WINDOWS
	static constexpr char CodeExecutableName[] = "Code.exe";
#elif PLATFORM_MAC || PLATFORM_LINUX
	static constexpr char CodeExecutableName[] = "code";
#else
	// Not implemented, but this needs to be able to be compiled without warnings on other platforms, so
	// we can't just error out here.
	static constexpr char[] CodeExecutableName = "";
#endif
	// Build a map of all VS Code processes, along with LSP processes.
	// This map then constructs the parent-child process hierarchy of LSP processes to their parent VS Code processes.
	FPlatformProcess::FProcEnumerator ProcessEnumerator;
	
	TMap<uint32, uint32> LSPAndParentPIDMap;
	LSPAndParentPIDMap.Reserve(8);
	
	// Code spawns child processes of itself, so we build that map here. (i.e. `Code.exe` can have a parent `Code.exe` process, and this can be nested.)
	TMap<uint32, uint32> CodePIDMap;
	CodePIDMap.Reserve(8);
	
	TArray<uint32_t> ResultPIDs;
	ResultPIDs.Reserve(64);
	
	while (ProcessEnumerator.MoveNext())
	{
		const FPlatformProcess::FProcEnumInfo CurrentProcessInfo = ProcessEnumerator.GetCurrent();
		const FString& ProcessName = CurrentProcessInfo.GetName();
		// NOTE: (yiliang.siew) This name is hardcoded as part of `BuildVerseCompilerCmd.bat`
		// and forms the final prefix of the shipping binary in the `.vsix` archive that is
		// distributed to end-users. If the name is changed in the future, this must be updated
		// as well to match that.
		if (ProcessName.StartsWith(TEXT("verse-lsp")))
		{
			const uint32 ParentPID = CurrentProcessInfo.GetParentPID();
			if (ParentPID != 0)
			{
				const FString ParentProcessName = FPaths::GetPathLeaf(FPlatformProcess::GetApplicationName(ParentPID));
				if (ParentProcessName == CodeExecutableName)
				{
					// Verse-lsp and its Code.exe parent
					LSPAndParentPIDMap.Add(CurrentProcessInfo.GetPID(), ParentPID);
				}
			}
		}
		else if (ProcessName == CodeExecutableName)
		{
			CodePIDMap.Add(CurrentProcessInfo.GetPID(), CurrentProcessInfo.GetParentPID());
		}
	}
	// Now that we've enumerated over all processes, we can decide which Code PID entries we're actually
	// interested in based on the entries in the LSP map.
	for (const auto& EntryPair : LSPAndParentPIDMap)
	{
		// This is the PID of the LSP server process.
		ResultPIDs.Add(EntryPair.Key);
		const uint32 CodeParentPID = EntryPair.Value;
		ResultPIDs.Add(CodeParentPID);
		const uint32* CodeAncestorPID = CodePIDMap.Find(CodeParentPID);
		while (CodeAncestorPID != nullptr && !ResultPIDs.Contains(*CodeAncestorPID))  // Again, because `Code.exe` processes are parented to each other in the process tree.
		{
			const FString ProcessName = FPaths::GetPathLeaf(FPlatformProcess::GetApplicationName(*CodeAncestorPID));
			if (ProcessName == CodeExecutableName)
			{
				ResultPIDs.Add(*CodeAncestorPID);
			}
			CodeAncestorPID = CodePIDMap.Find(*CodeAncestorPID);
		}
	}
	return ResultPIDs;
}
}	 // namespace

class FSolarisEditorCommands : public TCommands<FSolarisEditorCommands>
{
public:

	FSolarisEditorCommands()
		: TCommands<FSolarisEditorCommands>(TEXT("SolarisEditorCommands"), NSLOCTEXT("SolarisEditorCommands", "Solaris Editor Commands", "Solaris Editor Commands"), NAME_None, FCoreStyle::Get().GetStyleSetName())
	{
	}

	virtual ~FSolarisEditorCommands()
	{
	}

	SOLARISEDITOR_API virtual void RegisterCommands() override;

	TSharedPtr<FUICommandInfo> BuildVerse;
};

void FSolarisEditorCommands::RegisterCommands()
{
	UI_COMMAND(BuildVerse, "Build Verse Code", "Compile all Verse code in project", EUserInterfaceActionType::Button, FInputChord(EModifierKey::Control | EModifierKey::Shift, EKeys::B));
}

struct FVisualStudioCodeInstallerInfo
{
	TArray<FString> VSCodeInstallers;
	FString VSCodeInstallerDir;
	FString VSCodeInstalledPath;
	int32 InstalledMajor;
	int32 InstalledMinor;
	int32 InstallerMajor;
	int32 InstallerMinor;
	bool bVSCodeIsUserInstall;
};

namespace SolarisEditorPrivate {
	int32 RemoveReferencesToVerseDeadClassesEnabled = 1;

	FAutoConsoleVariableRef CVarRemoveReferencesToVerseDeadClassesEnabled(
		TEXT("SolarisEditor.RemoveReferencesToVerseDeadClassesEnabled"),
		RemoveReferencesToVerseDeadClassesEnabled,
		TEXT("Enable/Disable removing references to stale Verse Dead classes after a script recompilation"),
		ECVF_Default);

	enum class EDeadReferenceProcessorMode
	{
		GatherOnly,
		EliminateReferences
	};

	class FDeadReferenceProcessor : public FSimpleReferenceProcessorBase
	{
		const TSet<UObject*>& AllDeadInstances;

		FCriticalSection ModifyListCriticalSection;

		TSet<UObject*> ModifiedObjects;
		TSet<UObject*> DeadInstances;

		TSet<UObject*> NecroticObjects;
		TSet<UObject*> DeadTemplateInstances;

		EDeadReferenceProcessorMode ProcesssorMode = EDeadReferenceProcessorMode::GatherOnly;

		/**
		 * Returns true if a reference is nullable and the user should be warned.
		 * Note that we also return false when the user can't do anything about the issue we'd normally report.
		 * We still want to throw a warning to the log when this happens though.
		 */
		FORCEINLINE bool IsNullableReference(UObject* ReferencingObject, UObject* Object) const
		{
			// if the Object is a CDO or an inner of a CDO then the reference is not nullable or at least the user should not be warned about it
			for (UObject* MaybeCDO = Object; MaybeCDO; MaybeCDO = MaybeCDO->GetOuter())
			{
				if (MaybeCDO->HasAnyFlags(RF_ClassDefaultObject))
				{
					return false;
				}
			}
			return true;
		}

		// Returns true if a living object references something that is dead
		FORCEINLINE bool IsNecroticReference(const UObject* ReferencingObject, const UObject* Object) const
		{
			if (!ReferencingObject || ReferencingObject->IsA<UClass>())
			{
				return false;
			}

			if (!Object)
			{
				return false;
			}

			const UClass* ReferencingObjectClass = ReferencingObject->GetClass();
			const UClass* ObjectClass = Object->IsA<UClass>() ? Cast<UClass>(Object) : Object->GetClass();

			if (ReferencingObjectClass 
				&& !ReferencingObjectClass->HasAnyClassFlags(CLASS_NewerVersionExists) 
				&& ObjectClass 
				&& ObjectClass->HasAnyClassFlags(CLASS_NewerVersionExists))
			{
				return true;
			}

			return false;
		}

	public:
		FDeadReferenceProcessor(const TSet<UObject*>& InAllDeadClassInstances, EDeadReferenceProcessorMode InMode)
			: AllDeadInstances(InAllDeadClassInstances)
			, ProcesssorMode(InMode)
		{
		}

		TSet<UObject*>& GetModifiedObjects()
		{
			return ModifiedObjects;
		}

		TSet<UObject*>& GetDeadInstances()
		{
			return DeadInstances;
		}

		TSet<UObject*>& GetNecroticObjects()
		{
			return NecroticObjects;
		}

		TSet<UObject*>& GetDeadTemplateInstances()
		{
			return DeadTemplateInstances;
		}

		void HandleTokenStreamObjectReference(FGCArrayStruct& ObjectsToSerializeStruct, UObject* ReferencingObject, UObject*& Object, UE::GC::FTokenId TokenIndex, const EGCTokenType TokenType, bool bAllowReferenceElimination)
		{
			if (Object && bAllowReferenceElimination && AllDeadInstances.Contains(Object))
			{
				if (ReferencingObject &&
					ReferencingObject != Object) // Self referencing is ignored
				{
					// Add the referencing object to the list of objects to Modify once we finish processing all objects on multiple threads
					FScopeLock ObjectsToModifyLock(&ModifyListCriticalSection);
					if (IsNullableReference(ReferencingObject, Object))
					{
						ModifiedObjects.Add(ReferencingObject);
						DeadInstances.Add(Object);
					}
					else if (IsNecroticReference(ReferencingObject, Object))
					{
						NecroticObjects.Add(ReferencingObject);
						DeadTemplateInstances.Add(Object);
					}
				}
				if (ProcesssorMode == EDeadReferenceProcessorMode::EliminateReferences)
				{
					Object = nullptr;
				}
			}
		}


		void Run()
		{
			const int32 MaxNumberOfObjects = GUObjectArray.GetObjectArrayNum();
			const int32 NumThreads = GetNumCollectReferenceWorkers();
			const int32 NumberOfObjectsPerThread = (MaxNumberOfObjects / NumThreads) + 1;
			FDeadReferenceProcessor& Processor = *this;

			// Clear references to instances of outdated classes
			ParallelFor(TEXT("FSolarisEditor::RemoveReferencesToOutdatedClasses"), NumThreads, 1, [&Processor, NumberOfObjectsPerThread, NumThreads, MaxNumberOfObjects](int32 ThreadIndex)
			{
				int32 FirstObjectIndex = ThreadIndex * NumberOfObjectsPerThread;
				int32 NumObjects = (ThreadIndex < (NumThreads - 1)) ? NumberOfObjectsPerThread : (MaxNumberOfObjects - (NumThreads - 1) * NumberOfObjectsPerThread);

				TArray<UObject*> ObjectsToSerialize;
				ObjectsToSerialize.Reserve(NumberOfObjectsPerThread);

				for (int32 ObjectIndex = 0; ObjectIndex < NumObjects && (FirstObjectIndex + ObjectIndex) < MaxNumberOfObjects; ++ObjectIndex)
				{
					FUObjectItem& ObjectItem = GUObjectArray.GetObjectItemArrayUnsafe()[FirstObjectIndex + ObjectIndex];
					if (ObjectItem.GetObject() && ObjectItem.GetObject() != FGCObject::GGCObjectReferencer)
					{
						ObjectsToSerialize.Add(static_cast<UObject*>(ObjectItem.GetObject()));
					}
				}

				UE::GC::FWorkerContext Context;
				Context.SetInitialObjectsUnpadded(ObjectsToSerialize);
				{
					// Make sure GC is locked first since we're utilizing multiple threads.
					FGCScopeGuard GCGuard;
					CollectReferences(Processor, Context);
				}
			});
		}
	};
}

static void GatherDeadClasses(TArray<UVerseClass*>& OutDeadClasses)
{
	ForEachObjectOfClass(UVerseClass::StaticClass(), [&OutDeadClasses](UObject* Obj)
	{
		UVerseClass* VerseClass = CastChecked<UVerseClass>(Obj);
		if (VerseClass->HasAnyClassFlags(CLASS_NewerVersionExists))
		{
			OutDeadClasses.Add(VerseClass);
		}
	});
}

static void GatherAllDeadInstances(TSet<UObject*>& OutDeadInstances)
{
	// Find all dead classes
	TArray<UVerseClass*> DeadClasses;
	GatherDeadClasses(DeadClasses);

	// Gather all instances of dead classes
	for (UVerseClass* VerseClass : DeadClasses)
	{
		ForEachObjectOfClass(VerseClass, [&OutDeadInstances](UObject* Obj)
		{
			OutDeadInstances.Add(Obj);
		}
		, /* bIncludeDerivedClasses =*/ false
		, /* ExclusionFlags =*/ bIncludeCDOsInDeadClassesReferenceTraversal ? RF_NoFlags : RF_ClassDefaultObject); // RF_NoFlags ensures CDO:s are included as well.
	}
}

static void ParseDeadInstances(const TSet<UObject*>& InAllDeadClassInstances, TSet<UObject*>& OutDeadInstances, TSet<UObject*>& OutNecroticObjects, TSet<UObject*>& OutDeadTemplateInstances)
{
	using namespace SolarisEditorPrivate;

	FDeadReferenceProcessor DeadInstanceGatherer(InAllDeadClassInstances, EDeadReferenceProcessorMode::GatherOnly);
	DeadInstanceGatherer.Run();
	OutDeadInstances = MoveTemp(DeadInstanceGatherer.GetDeadInstances());
	OutNecroticObjects = MoveTemp(DeadInstanceGatherer.GetNecroticObjects());
	OutDeadTemplateInstances = MoveTemp(DeadInstanceGatherer.GetDeadTemplateInstances());
}

static void GetObjectVerseClasses(const TSet<UObject*>& Instances, TSet<UVerseClass*>& OutClasses)
{
	for (UObject* Object : Instances)
	{
		OutClasses.Add(CastChecked<UVerseClass>(Object->GetClass()));
	}
}

/* FSolarisEditor
 *****************************************************************************/

class FSolarisEditor final : public TSharedFromThis<FSolarisEditor>, public FTickableEditorObject
{
public:
	FSolarisEditor();
	~FSolarisEditor();

public:
	FDelegateHandle OnBuildStartedHandle;
	FDelegateHandle OnBuildDiagnosticHandle;
	FDelegateHandle OnBuildAssetsDigestDiagnosticHandle;
	FDelegateHandle OnBuildCompleteHandle;
	FDelegateHandle OnBuildAssetsDigestCompleteHandle;
	
	TArray<FSolDiagnostic> BuildDiagnostics;
	TArray<FSolDiagnostic> AssetsDigestDiagnostics;
	TWeakPtr<SNotificationItem> ActiveErrNotification;
	TStrongObjectPtr<UContentBrowserFileDataSource> VerseFileDataSource;

	/// The digest files written for one package
	struct FPackageDigestSettings
	{
		FString UnfilteredDigestFilePath;
		FString FilteredDigestFilePath;
	};
	/// The current project, and what was last written for it to skip rewriting files that are up to date and to map digest locations to the files
	struct FCurrentProjectInfo
	{
		/// Name of the project. If empty, use FApp::GetProjectName()
		FString Name;
		/// Verse path of the project's root plugin
		FString VersePath;
		FString FilterVersePath;
		TMap<FString, TArray<uLang::FSolFingerprint>> OutputFingerprints;
		TMap<FString, FPackageDigestSettings> DigestSettingsByPackage;
	};
	FCurrentProjectInfo CurrentProjectInfo;

	/// Maps a location in a package's in-memory unfiltered digest to the location in the digest files written for it, preferring the filtered digest
	void FindWrittenDigestLocation(const Verse::Vst::Node& Node, FString& InOutFilePath, int32& InOutRow, int32& InOutColumn) const;

	// Content directories where Verse files can be edited
	TArray<uLang::CUTF8String> ProjectContentDirs;

	// Cached workspace folders from the last SerializeSourceProject call (for VerseExplorer v2.0)
	TArray<FVerseWorkspaceFolder> CachedWorkspaceFolders;

// TODO: (YiLiangSiew) Change to uLang strings at a later date.
	FString VSCodeWorkspaceFilePath;

	// Names of current user permissions
	TSet<FString> CurrentPermissionRoles;

	// Whether the user has Epic developer permission
	bool bHasEpicDeveloperPermission = false;

	// Whether bVKRestrictiveMode is enabled, and things like user permission checks should be enforced
	bool bVKRestrictiveModeEnabled = false;

	FAutoConsoleCommand ForceLinkCommand;

	// Stored as a member, since we cannot create on-demand where it's used (inside a const function)
	SolBuildNotifications::FForceLinkDelegate ForceLinkDelegate;

	// Current Instance of VPL Ide
	TWeakPtr<IVersaTilesIde> VersaTilesIde;

	// Live instances of VerseExplorer v2.0 (when sol.UseVerseExplorer2 is true). Several may be open at
	// once - the standalone explorer tab plus any explorer embedded by another tool.
	TArray<TWeakPtr<SVerseExplorer>> VerseExplorers;

	/** Push current project name, workspace folders, and content dirs to every live VerseExplorer v2.0 widget */
	void UpdateVerseExplorerV2();

	SolBuildNotifications::FRebuildDelegate RebuildDelegate;

	bool bReflectedAssetsMightHaveChangedSinceLastBuild;
	bool bShowAutoSaveDisabledNotification;
	TUniquePtr<FPackageAutoSaverScopeGuard> SuspendAutoSaveGuard;

	void InitTopToolbar(UToolMenu* InNewToolMenu);
	void InitToolMenuData(); 

	void EditVerseFileInVisualVerse(const uLang::CUTF8String FilePath);
	
	bool SerializeSourceProject(const TSharedRef<ISolIdeSourceProject>& SourceProject, const uLang::DigestUtils::EDigestWriteFlags WriteFlags, uLang::CUTF8String FilterVersePath, const TSharedPtr<ISolarisIde>& AssetDigestIde = nullptr);

	bool GenerateProjectFiles(const TSharedPtr<ISolarisIde>& AssetDigestIde = nullptr);
	uLang::CUTF8String GenerateProjectFilePath();

	void BindRebuildDelegate()
	{
		RebuildDelegate = SolBuildNotifications::FRebuildDelegate::CreateStatic([] {
			return ISolarisLoadCompilerModule::Get().RequestRebuild({});
		});
	}

	void InvalidateCachedAllVersePackages();
	void BuildScripts(const ISolarisEditorModule::EBuildScriptsInstigator BuildInstigator = ISolarisEditorModule::EBuildScriptsInstigator::Unspecified);

	/*
	 * This function executes a Verse Build when a specified `.verse` file is registered in the AssetRegistry.
	 * It exists because there are cases where we want to build immediately after adding a new `.verse` file
	 * - ie: When a new creative device is added we want to compile so that we can see the device in the content browser. 
	 * We cannot simply trigger a build after adding the file as the Verse Compiler relies on the Asset Registry to find `.verse` files 
	 * which may not have had time to Tick() so instead we rely on the Asset Registry notifying us when the file has been registered.
	 * This function does not support being called multiple times before the Asset Registry is given a chance to tick (ie: only single file action's supported)
	 * 
	 * @param VerseFilePath		The `.verse` file path.
	 */
	void BuildScriptsOnAssetRegistryVerseFileAction(const FString& VerseFilePath, const EVerseFileAction Action);

	/** Releases the Verse packages whose last Verse file was deleted. Call once a full build succeeded without them. */
	void ReleaseRemovedVersePackages();

	bool CanBuildScripts() const;
	void OpenVSCode();
	
	void PromptWithVerseTemplates(FString& FileName, FString& FileContents) const;	
	
	void ResetBuildScriptsIcon();
	void UpdateVersaTilesIde();

	// Handler for when a VerseStruct type instance is added to an @editable array property
	void OnPropertyChanged(UObject* ObjectBeingModified, FPropertyChangedEvent& PropertyChangedEvent);

private:

	// FTickableGameObject interface
	void Tick(float DeltaTime) override;
	TStatId GetStatId() const override;
	//~ End FTickableEditorObject interface

	void OnAssetFilesLoaded();
	void OnAssetAdded(const struct FAssetData& AssetData);
	void OnAssetRemoved(const struct FAssetData& AssetData);
	void OnAssetRenamed(const struct FAssetData& AssetData, const FString& OldObjectPath);
	void OnAssetChange(const struct FAssetData& AssetData, FStringView ObjectPath);
	bool IsRelevantAsset(const struct FAssetData& AssetData, FStringView ObjectPath) const;

	FText GetVerseButtonTooltip() const;

	// Verse packages whose last Verse file was deleted. A package that refers to one keeps its compiled types and Verse paths
	// until a build rebuilds it without them, so they are only released once a full build succeeds.
	TSet<FName> RemovedVersePackageNames;

	FDelegateHandle BuildOnVerseFileAddedHandle;
	FDelegateHandle BuildOnVerseFileRemovedHandle;
	FDelegateHandle GlobalBuildOnVerseFileAddedHandle;
	FDelegateHandle GlobalBuildOnVerseFileRemovedHandle;
	FSlateIcon BuildScriptsIcon;
	FDelegateHandle OnPropertyChangedHandle;
	FDelegateHandle OnFilesLoadedHandle;
	FDelegateHandle OnAssetAddedHandle;
	FDelegateHandle OnAssetRemovedHandle;
	FDelegateHandle OnAssetRenamedHandle;

public:
	bool bEditorLoadingComplete;
	
	FSlateIcon BuildScriptsLoadingIcon;
	FSlateIcon BuildScriptsSuccessIcon;
	FSlateIcon BuildScriptsWarningIcon;
	FSlateIcon BuildScriptsErrorIcon;
	FSlateIcon* CurrentBuildScriptsIcon;
	
private:
	/*
	 * This queue is used for coalescing multiple events from the asset registry that may happen on a single
	 * "action". For example:
	 * File add: emits an add, then two modified events.
	 * File delete: emits a single deletion event.
	 * File rename: emits a remove, then an add event.
	 */
	TArray<FVerseFileEvent> VerseFileEventsQueue;
	
	/// This is used to determine when to de-queue events from the file event queue and coalesce them.
	float TimeElapsedSinceLastFileEvent;
	
	static constexpr float FileEventProcessingIntervalInSeconds = 0.5f;  // 500ms is an arbitrarily chosen interval for now.

};

FSolarisEditor::FSolarisEditor()
	: ForceLinkCommand(TEXT("sol.ForceLink"),
		TEXT("Attempts to forcefully complete dynamic script binding/linking (will error if unable). NOTE: This will likely mean loading additional C++ modules."),
		FConsoleCommandWithArgsDelegate::CreateLambda([this](const TArray<FString>& /*Args*/)
			{
				if (ForceLinkDelegate.IsBound())
				{
					ForceLinkDelegate.Execute();
				}
			})
		),
	  bReflectedAssetsMightHaveChangedSinceLastBuild(false),
	  bShowAutoSaveDisabledNotification(true),
	  BuildScriptsIcon(FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::VerseIcon)),
	  bEditorLoadingComplete(false),
	  BuildScriptsLoadingIcon(FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::BuildScriptsLoadingIconStyleName)),
	  BuildScriptsSuccessIcon(FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::BuildScriptsSuccessIconStyleName)),
	  BuildScriptsWarningIcon(FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::BuildScriptsWarningIconStyleName)),
	  BuildScriptsErrorIcon(FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::BuildScriptsErrorIconStyleName)),
	  CurrentBuildScriptsIcon(&BuildScriptsIcon),
	  TimeElapsedSinceLastFileEvent(0.0f)
{
	// Seed the uproject workspace before a host can select its own Verse project.
	if (UE::Private::GIsVerseUObjectBindingActive && FApp::HasProjectName())
	{
		CurrentProjectInfo.Name = FApp::GetProjectName();
		ProjectContentDirs.Add(FULangConversionUtils::FStringToULangStr(
			FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir())));
	}


	// Register to be notified when properties are edited so we can call the $Factory functions when structures are added to @editable arrays
	OnPropertyChangedHandle = FCoreUObjectDelegates::OnObjectPropertyChanged.AddRaw(this, &FSolarisEditor::OnPropertyChanged);
	
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::Get().LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	OnFilesLoadedHandle = AssetRegistryModule.Get().OnFilesLoaded().AddRaw(this, &FSolarisEditor::OnAssetFilesLoaded);

	// Reserving a reasonable size for the event queue to start off with.
	VerseFileEventsQueue.Reserve(64);

	// Initialize the callbacks that should fire off when the asset registry detects Verse file events.
	// This is done here as well so that if an end-user adds/removes files from outside of UEFN (i.e. in VS Code,
	// or adding/removing files from the filesystem directly), that the editor updates to reflect that state
	// automatically as well.
	IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
	auto OnVerseAddedHelper = [&](const FName VerseFilePath) -> void
	{
		if (!bEditorLoadingComplete)
		{
			return;
		}
		VerseFileEventsQueue.Add({VerseFilePath, EVerseFileAction::Added});
		// Reset the timer; the time slice is extended to allow for any new incoming events after this one.
		// Eventually when the timer runs out, then we coalesce the events in `Tick` and fire off the rebuilds required.
		TimeElapsedSinceLastFileEvent = 0.0f;
	};

	auto OnVerseRemovedHelper = [&](const FName VerseFilePath) -> void
	{
		if (!bEditorLoadingComplete)
		{
			return;
		}
		VerseFileEventsQueue.Add({VerseFilePath, EVerseFileAction::Removed});
		TimeElapsedSinceLastFileEvent = 0.0f;
	};
	GlobalBuildOnVerseFileAddedHandle = AssetRegistry.OnVerseAdded().AddLambda(OnVerseAddedHelper);
	GlobalBuildOnVerseFileRemovedHandle = AssetRegistry.OnVerseRemoved().AddLambda(OnVerseRemovedHelper);
}

FSolarisEditor::~FSolarisEditor()
{
	if (FAssetRegistryModule* AssetRegistryModule = FModuleManager::Get().GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry")))
	{
		AssetRegistryModule->Get().OnFilesLoaded().Remove(OnFilesLoadedHandle);
		AssetRegistryModule->Get().OnAssetAdded().Remove(OnAssetAddedHandle);
		AssetRegistryModule->Get().OnAssetRemoved().Remove(OnAssetRemovedHandle);
		AssetRegistryModule->Get().OnAssetRenamed().Remove(OnAssetRenamedHandle);
	}

	FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(OnPropertyChangedHandle);
	OnPropertyChangedHandle.Reset();
	
	// Cleanup the callbacks that might be dangling for dealing with Verse file events.
	IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
	if (AssetRegistry)
	{
		AssetRegistry->OnVerseAdded().Remove(GlobalBuildOnVerseFileAddedHandle);
		AssetRegistry->OnVerseRemoved().Remove(GlobalBuildOnVerseFileRemovedHandle);
	}
}

/// @deprecated This is the callback executed from the content browser, which is no longer to be used.
/// Use `FSolarisEditorModule::OpenVisualVerseTab` as the new entry point for UEFN integration instead.
void FSolarisEditor::EditVerseFileInVisualVerse(const uLang::CUTF8String FilePath)
{
	ISolarisModule& SolModule = ISolarisModule::Get();

	const TSharedRef<SDockTab> DockTab = SNew(SDockTab)
		.TabRole(ETabRole::NomadTab);

	if (!this->VersaTilesIde.IsValid())
	{
		FVisualVerseBuildDelegates Config = {};
		Config.VerseRebuild_Delegate.BindRaw(this, &FSolarisEditor::BuildScripts, ISolarisEditorModule::EBuildScriptsInstigator::User);
		Config.VerseFileAction_Delegate.BindRaw(this, &FSolarisEditor::BuildScriptsOnAssetRegistryVerseFileAction);
		Config.InvalidateCachedAllVersePackages_Delegate.BindRaw(this, &FSolarisEditor::InvalidateCachedAllVersePackages);
		Config.NewVerseTemplate_Delegate.BindRaw(this, &FSolarisEditor::PromptWithVerseTemplates);

		const uLang::CUTF8String VerseProjectFilePath = GenerateProjectFilePath();
		this->VersaTilesIde = SolModule.MakeVplIde(VerseProjectFilePath, FilePath, uLang::EVersaTilesIdeLayout::AllEnabled, DockTab, Config);
		// TODO: (YiLiangSiew) This path cannot be enabled from here.
		// this->VersaTilesIde.Pin()->OnOpenWithVSCodeRequested.BindRaw(, &FSolarisEditorModule::OnOpenWithVSCodeRequested);
	}
	else
	{
		VersaTilesIde.Pin()->CreateOrBringForwardDocument(FilePath);
	}
}

uLang::CUTF8String FSolarisEditor::GenerateProjectFilePath() 
{
	const TCHAR* ProjectName = CurrentProjectInfo.Name.IsEmpty() ? FApp::GetProjectName() : *CurrentProjectInfo.Name;
	const FString VerseProjectFilePath = FVersePackagePaths::GetDefaultVerseProjectFilePath(ProjectName);
	UE_LOGF(LogSolarisEditor, Verbose, "Project file path regenerated: %ls", *VerseProjectFilePath);
	return FULangConversionUtils::FStringToULangStr(VerseProjectFilePath);
}

AUTORTFM_DISABLE bool AddDefaultVSCodeSettings(uLang::JSONDocument* JSON, const uLang::CUTF8StringView& WorkspaceFilePath)
{
	// this function expects a JSON object which it can append to!
	check(JSON->IsObject());
	auto& Allocator = JSON->GetAllocator();

	//(jcotton) Check for and read in any existing workspace file so some settings can be checked as to whether they have already been set.
	//			This is how we tell whether a user has turned a setting off and thus we shouldn't overwrite with default.
	TSharedPtr<FJsonObject> ExistingJSONWorkspace = nullptr;
	FString FilePath = FULangConversionUtils::ULangStrToFString(WorkspaceFilePath);
	if (FPaths::FileExists(FilePath))
	{
		FString JsonContent;
		if (FFileHelper::LoadFileToString(JsonContent, *FilePath))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(JsonContent);
			FJsonSerializer::Deserialize(JsonReader, ExistingJSONWorkspace);
		}
		else
		{
			return false;
		}
	}

	// SettingsValue
	{
		// These settings correspond to VS Code recognized preference settings. If Microsoft updates these,
		// the keys here must be updated to be in sync as well.
		static constexpr char VSCodeWorkspaceSettingsKey[] = "settings";
		static constexpr char VSCodeAutosaveSettingsKey[] = "files.autoSave";
		static constexpr char VSCodeExcludedFilesSettingsKey[] = "files.exclude";
		static constexpr char VSCodeColorThemeSettingsKey[] = "workbench.colorTheme";
		static constexpr char VSCodeBracketPairColorizationSettingsKey[] = "editor.bracketPairColorization.enabled";
		static constexpr char VSCodeAcceptSuggestionOnEnterKey[] = "editor.acceptSuggestionOnEnter";
		static constexpr char VSCodeSaveBeforeStartSettingsKey[] = "debug.saveBeforeStart";

		uLang::JSONValue SettingsValue;
		SettingsValue.SetObject();

		uLang::JSONValue FilesExcludeValue;
		FilesExcludeValue.SetObject();
		FilesExcludeValue.AddMember("**/*.uasset", true, Allocator);
		FilesExcludeValue.AddMember("**/*.umap", true, Allocator);
		FilesExcludeValue.AddMember("**/*.png", true, Allocator);
		FilesExcludeValue.AddMember("**/*.jpg", true, Allocator);
		FilesExcludeValue.AddMember("**/*.tga", true, Allocator);
		FilesExcludeValue.AddMember("_INT", true, Allocator);
		
		// We do not want the average end-user editing the automatically-generated `.vproject`. People who know what they're doing
		// can just navigate to the file directly.
		FilesExcludeValue.AddMember("**/*.vproject", true, Allocator);
		// NOTE: (yiliang.siew) We don't want source maps to be visible to the end-user
		FilesExcludeValue.AddMember("**/*.digest.verse.map", true, Allocator);

		uLang::JSONValue ExternalActorsFolderName;
		ExternalActorsFolderName.SetString(*FULangConversionUtils::TCharToULangStr(FPackagePath::GetExternalActorsFolderName()), Allocator);
		FilesExcludeValue.AddMember(ExternalActorsFolderName, true, Allocator);

		uLang::JSONValue ExternalObjectsFolderName;
		ExternalObjectsFolderName.SetString(*FULangConversionUtils::TCharToULangStr(FPackagePath::GetExternalObjectsFolderName()), Allocator);
		FilesExcludeValue.AddMember(ExternalObjectsFolderName, true, Allocator);

		// TODO: (yiliang.siew) Standardize how these names are determined in the content browser.
		uLang::JSONValue SharedCollectionsFolderName;
		SharedCollectionsFolderName.SetString("Collections", Allocator);
		FilesExcludeValue.AddMember(SharedCollectionsFolderName, true, Allocator);

		uLang::JSONValue PrivateCollectionsFolderName;
		PrivateCollectionsFolderName.SetString("Developers", Allocator);
		FilesExcludeValue.AddMember(PrivateCollectionsFolderName, true, Allocator);

		SettingsValue.AddMember(VSCodeExcludedFilesSettingsKey, FilesExcludeValue, Allocator);

		FString UserSettingsPath;
		const bool bUserSettingsExist = GetUserVSCodeSettingsPath(UserSettingsPath);
		TSharedPtr<FJsonObject> UserSettingsObject = nullptr;
		if (bUserSettingsExist)
		{
			FString UserSettings;
			if (FFileHelper::LoadFileToString(UserSettings, *UserSettingsPath))
			{
				const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(UserSettings);
				FJsonSerializer::Deserialize(JsonReader, UserSettingsObject);
			}
		}
		EVSCodeSettingsType VSCodeSettingsType;
		const TSharedPtr<FJsonValue> AutosaveSettingValue = DetermineVSCodeSettingValue(VSCodeAutosaveSettingsKey, UserSettingsObject, ExistingJSONWorkspace, VSCodeWorkspaceSettingsKey, VSCodeSettingsType);
		// If the setting exists in either the workspace already, or the user settings, we don't stomp on it. If it's in the workspace, we
		// re-write it out, and if it's in the user settings, we just don't write it out at all and let the user settings override the workspace ones naturally.
		if (!AutosaveSettingValue)
		{
			SettingsValue.AddMember(VSCodeAutosaveSettingsKey, uLang::JSONValue("onWindowChange"), Allocator);
		}
		else if (VSCodeSettingsType == EVSCodeSettingsType::Workspace)
		{
			uLang::JSONValue AutosaveJSONValue = {};
			AutosaveJSONValue.SetString(*FULangConversionUtils::FStringToULangStr(AutosaveSettingValue->AsString()), Allocator);
			SettingsValue.AddMember(VSCodeAutosaveSettingsKey, AutosaveJSONValue, Allocator);
		}

		const TSharedPtr<FJsonValue> ThemeSettingValue = DetermineVSCodeSettingValue(VSCodeColorThemeSettingsKey, UserSettingsObject, ExistingJSONWorkspace, VSCodeWorkspaceSettingsKey, VSCodeSettingsType);
		if (!ThemeSettingValue)
		{
			// NOTE: (yiliang.siew) The theme name is referenced from the `package.json` file that is located in-source
			// with the Verse VS Code extension. These two _must_ be kept in-sync!
			SettingsValue.AddMember(VSCodeColorThemeSettingsKey, "Verse (Dark)", Allocator);
		}
		else if (VSCodeSettingsType == EVSCodeSettingsType::Workspace)
		{
			uLang::JSONValue ThemeJSONValue = {};
			ThemeJSONValue.SetString(*FULangConversionUtils::FStringToULangStr(ThemeSettingValue->AsString()), Allocator);
			SettingsValue.AddMember(VSCodeColorThemeSettingsKey, ThemeJSONValue, Allocator);
		}

		const TSharedPtr<FJsonValue> BracketPairColorizationSettingValue = DetermineVSCodeSettingValue(VSCodeBracketPairColorizationSettingsKey, UserSettingsObject, ExistingJSONWorkspace, VSCodeWorkspaceSettingsKey, VSCodeSettingsType);
		if (!BracketPairColorizationSettingValue)
		{
			// We turn off rainbow braces because it otherwise highlights `[]` instances differently when they are in
			// different contexts (i.e. `[]int` being a return type versus a parameter.)
			SettingsValue.AddMember(VSCodeBracketPairColorizationSettingsKey, false, Allocator);
		}
		else if (VSCodeSettingsType == EVSCodeSettingsType::Workspace)
		{
			SettingsValue.AddMember(VSCodeBracketPairColorizationSettingsKey, BracketPairColorizationSettingValue->AsBool(), Allocator);
		}
		
		const TSharedPtr<FJsonValue> AcceptSSuggestionOnEnterSettingValue = DetermineVSCodeSettingValue(VSCodeAcceptSuggestionOnEnterKey, UserSettingsObject, ExistingJSONWorkspace, VSCodeWorkspaceSettingsKey, VSCodeSettingsType);
		if (!AcceptSSuggestionOnEnterSettingValue)
		{
			// We suggest disabling this altogether so that suggestions can't be chosen when entering
			// a new line i.e. when typing `A := class:`, if a suggestion is shown after typing the last colon,
			// hitting `[Enter]` would choose that suggestion instead of adding a newline. This way, `[Tab]` is explicitly
			// used for selecting suggestions.
			SettingsValue.AddMember(VSCodeAcceptSuggestionOnEnterKey, "off", Allocator);
		}
		else if (VSCodeSettingsType == EVSCodeSettingsType::Workspace)
		{
			uLang::JSONValue ThemeJSONValue = {};
			ThemeJSONValue.SetString(*FULangConversionUtils::FStringToULangStr(AcceptSSuggestionOnEnterSettingValue->AsString()), Allocator);
			SettingsValue.AddMember(VSCodeAcceptSuggestionOnEnterKey, ThemeJSONValue, Allocator);
		}

		const TSharedPtr<FJsonValue> SaveBeforeStartSettingValue = DetermineVSCodeSettingValue(VSCodeSaveBeforeStartSettingsKey, UserSettingsObject, ExistingJSONWorkspace, VSCodeWorkspaceSettingsKey, VSCodeSettingsType);
		// the VSCode default is "allEditorsInActiveGroup" which is what we want but we need to preserve users turning this off
		if (VSCodeSettingsType == EVSCodeSettingsType::Workspace)
		{
			uLang::JSONValue SaveBeforeStartJSONValue = {};
			SaveBeforeStartJSONValue.SetString(*FULangConversionUtils::FStringToULangStr(SaveBeforeStartSettingValue->AsString()), Allocator);
			SettingsValue.AddMember(VSCodeSaveBeforeStartSettingsKey, SaveBeforeStartJSONValue, Allocator);
		}

		JSON->AddMember(VSCodeWorkspaceSettingsKey, SettingsValue, Allocator);
	}

	return true;
}

namespace
{
/// Gets the semantic program from the last build of an IDE, if there is one
AUTORTFM_DISABLE uLang::TSPtr<uLang::CSemanticProgram> GetSemanticProgram(const TSharedPtr<ISolarisIde>& Ide)
{
	if (Ide.IsValid())
	{
		if (const uLang::TSPtr<uLang::CProgramBuildManager> BuildManager = Ide->GetBuildManager())
		{
			return BuildManager->GetProgramContext()._Program;
		}
	}
	return uLang::TSPtr<uLang::CSemanticProgram>();
}

/// Checks whether the fingerprints that a file was last written from are the same as the current ones
AUTORTFM_DISABLE bool AreFingerprintsUnchanged(const TArray<uLang::FSolFingerprint>* WrittenFingerprints, const TArray<uLang::FSolFingerprint>& Fingerprints)
{
	return WrittenFingerprints && *WrittenFingerprints == Fingerprints;
}

/// Gets the package's fingerprint if its digest was built at that fingerprint, otherwise Zero
AUTORTFM_DISABLE uLang::FSolFingerprint GetFingerprintForPackageWithDigest(const uLang::CSourcePackage& Package)
{
	const FName PackageName = FULangConversionUtils::ULangStrToFName(Package.GetName());
	const TSharedRef<ISolarisRuntime> Runtime = ISolarisModule::Get().GetRuntime();
	const uLang::FSolFingerprint& Fingerprint = Package.GetFingerprint();
	if (Runtime->IsCompiled(PackageName) == Verse::EVersePackageCompiled::Loaded
		|| Runtime->GetLastBuildFingerprint(PackageName, uLang::SBuildParams{._bGenerateDigests = true, ._bGenerateCode = false}) == Fingerprint)
	{
		return Fingerprint;
	}
	return uLang::FSolFingerprint::Zero;
}

/// Gets the asset manifest that an Assets package is compiled from, if the package is an Assets package
AUTORTFM_DISABLE uLang::TOptional<uLang::CUTF8String> GetAssetManifestText(const uLang::CSourcePackage& Package)
{
	if (Verse::FPackageName::GetPackageType(UTF8_TO_TCHAR(*Package.GetName())) != EVersePackageType::Assets || Package._RootModule->_SourceSnippets.Num() != 1)
	{
		return uLang::EResult::Unspecified;
	}
	return Package._RootModule->_SourceSnippets[0]->GetText();
}

AUTORTFM_DISABLE FString GetAssetManifestFilePath(const FString& ProjectName, const uLang::CSourcePackage& Package)
{
	return FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultVerseAssetManifestFilePath(*ProjectName, Verse::FPackageName::GetMountPointName(UTF8_TO_TCHAR(*Package.GetName()))));
}

/// Writes a digest file and marks it read-only
AUTORTFM_DISABLE bool WriteDigestFile(uLang::IFileSystem& Filesystem, const FString& DigestFilePath, const uLang::CUTF8String& DigestText)
{
	const FString DigestDirectory = FPaths::GetPath(DigestFilePath);
	if (!IFileManager::Get().MakeDirectory(*DigestDirectory, true))
	{
		UE_LOGF(LogSolarisEditor, Error, "Failed to create directory for digest: %ls!", *DigestDirectory);
		return false;
	}

	// Save digest as single file inside that directory
	if (!FFileHelper::SaveStringToFile(
			*FULangConversionUtils::ULangStrToFString(DigestText),
			*DigestFilePath,
			FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
			&IFileManager::Get(),
			EFileWrite::FILEWRITE_EvenIfReadOnly))
	{
		UE_LOGF(LogSolarisEditor, Error, "Failed to save digest code: %ls!", *DigestFilePath);
		return false;
	}

	// Mark the digest file as read-only so that users are discouraged from editing it.
	ensureMsgf(Filesystem.SetReadOnly(FULangConversionUtils::FStringToULangStr(DigestFilePath).AsCString(), true), TEXT("Failed to set the digest file: %s as read-only!"), *DigestFilePath);
	return true;
}

/// Writes the source map that maps a filtered digest back to the unfiltered digests/asset manifest sources.
AUTORTFM_DISABLE void WriteDigestSourceMap(
	uLang::IFileSystem& Filesystem,
	const FString& FilteredDigestFilePath,
	const uLang::CUTF8String& FilteredDigestText,
	const uLang::CUTF8String& FilteredVersePath,
	TArray<FVerseDigestSourceMapSource> Sources)
{
	const FString SourceMapDirectory = FPaths::GetPath(FilteredDigestFilePath) / TEXT("");
	for (FVerseDigestSourceMapSource& Source : Sources)
	{
		FPaths::MakePathRelativeTo(Source.Path, *SourceMapDirectory);
	}

	const FString SourceMapFilePath = FilteredDigestFilePath + UTF8_TO_TCHAR(uLang::DigestUtils::DigestSourceMapExt);
	FString SourceMap;
	if (!GenerateVerseDigestSourceMap(
			FPaths::GetCleanFilename(FilteredDigestFilePath),
			FilteredDigestText,
			FilteredVersePath,
			Sources,
			SourceMap))
	{
		IFileManager::Get().Delete(*SourceMapFilePath, /*RequireExists*/ false, /*EvenReadOnly*/ true, /*Quiet*/ true);
		return;
	}
	if (!FFileHelper::SaveStringToFile(
			SourceMap,
			*SourceMapFilePath,
			FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
			&IFileManager::Get(),
			EFileWrite::FILEWRITE_EvenIfReadOnly))
	{
		UE_LOGF(LogSolarisEditor, Warning, "Failed to save digest source map: %ls!", *SourceMapFilePath);
		return;
	}
	Filesystem.SetReadOnly(FULangConversionUtils::FStringToULangStr(SourceMapFilePath).AsCString(), true);
}

/// Deletes the files under a directory that are not in FilesToKeep, then the directories left empty
AUTORTFM_DISABLE void DeleteStaleFiles(const FString& Directory, const TSet<FString>& FilesToKeep)
{
	IFileManager& FileManager = IFileManager::Get();
	TArray<FString> StaleFiles;
	TArray<FString> Directories;
	FileManager.IterateDirectoryRecursively(*Directory, [&StaleFiles, &Directories, &FilesToKeep] AUTORTFM_DISABLE (const TCHAR* Path, bool bIsDirectory)
	{
		if (bIsDirectory)
		{
			Directories.Add(Path);
		}
		else if (!FilesToKeep.Contains(FPaths::ConvertRelativePathToFull(Path)))
		{
			StaleFiles.Add(Path);
		}
		return true;
	});
	for (const FString& StaleFile : StaleFiles)
	{
		FileManager.Delete(*StaleFile, /*RequireExists*/ false, /*EvenReadOnly*/ true, /*Quiet*/ true);
	}
	Directories.Sort([](const FString& A, const FString& B) { return A.Len() > B.Len(); });
	for (const FString& EmptyDirectory : Directories)
	{
		FileManager.DeleteDirectory(*EmptyDirectory, /*RequireExists*/ false, /*Tree*/ false);
	}
}
}	 // namespace

// Writes out three artifacts based on the in-memory source project:
//   - .digest.verse files
//   - .vproject (the compiler/LSP graph of packages)
//   - .code-workspace
//
// Behaviour across Verse.AmalgamateDigests x bShowBuiltInSource:
//
//   bShowBuiltInSource (amalgamated or not):
//     - .digest(s):       API digests skipped (source is on disk)
//     - .vproject:        individual API entries pointing at their real source dirs
//     - .code-workspace:  same as .vproject
//
//   !bShowBuiltInSource + amalgamated:
//     - .digest(s):       unfiltered per-API digests, and filtered amalgamated VRI digests
//     - .vproject:        individual API entries pointing at their unfiltered digest dirs
//     - .code-workspace:  the filtered amalgamated VRI digests under 'Built-in Digests'
//
//   !bShowBuiltInSource + non-amalgamated:
//     - .digest(s):       unfiltered per-API digests, and filtered per-API digests
//     - .vproject:        individual API entries pointing at their unfiltered digest dirs
//     - .code-workspace:  the filtered per-API digests grouped by VRI under 'Built-in Digests', ie the workspace
//                         folder loop drops their per-package folders so only the VRI grouping appears
bool FSolarisEditor::SerializeSourceProject(const TSharedRef<ISolIdeSourceProject>& SourceProject, const uLang::DigestUtils::EDigestWriteFlags WriteFlags, uLang::CUTF8String FilterVersePath, const TSharedPtr<ISolarisIde>& AssetDigestIde)
{
	AutoRTFM::UnreachableIfClosed();

	const FString ProjectName = SourceProject->GetProjectName();
	const FString VerseProjectFilePath = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultVerseProjectFilePath(*ProjectName));
	VSCodeWorkspaceFilePath = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultVSCodeWorkspaceFilePath(*ProjectName));
	const FString ProjectDirectoryPath = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultVerseProjectSavedDir(*ProjectName));
	const FString BuiltInDigestsPath = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultBuiltInVerseDigestsDir(*ProjectName));
	// NOTE: (yiliang.siew) We call the unfiltered digests "private" digests in what end-users can see.
	const FString UnfilteredDigestsPath = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultPrivateVerseDigestsDir(*ProjectName));
	const uLang::CUTF8String ProjectNameUtf8 = FULangConversionUtils::FStringToULangStr(ProjectName);
	const uLang::CUTF8String VerseProjectFilePathUtf8 = FULangConversionUtils::FStringToULangStr(VerseProjectFilePath);
	const uLang::CUTF8String VSCodeWorkspaceFilePathUtf8 = FULangConversionUtils::FStringToULangStr(VSCodeWorkspaceFilePath);
	const uLang::CUTF8String ProjectDirectoryPathUtf8 = FULangConversionUtils::FStringToULangStr(ProjectDirectoryPath);

	const bool bWriteVerseProjectFile = EnumHasAnyFlags(WriteFlags, uLang::DigestUtils::EDigestWriteFlags::WriteVerseProjectFile);
	const bool bWriteVSCodeWorkspaceFile = EnumHasAnyFlags(WriteFlags, uLang::DigestUtils::EDigestWriteFlags::WriteVSCodeWorkspaceFile);
	const bool bShouldAmalgamateDigests = EnumHasAnyFlags(WriteFlags, uLang::DigestUtils::EDigestWriteFlags::AmalgamateDigests);
	const bool bWriteOnlyUserAssetDigests = EnumHasAnyFlags(WriteFlags, uLang::DigestUtils::EDigestWriteFlags::OnlyUserAssetDigests);
	const bool bWriteUnfilteredDigests = bWriteVerseProjectFile || bWriteOnlyUserAssetDigests;

	uLang::TSRef<FSolFileSystemBroker> Filesystem = uLang::TSRef<FSolFileSystemBroker>::New();
	const uLang::TSRef<uLang::CSourceProject> Project = SourceProject->GetProject();

	// NOTE: (yiliang.siew) Filtered digests are generated from the semantic programs of the last builds, as seen from the module at FilterVersePath
	const uLang::TSPtr<uLang::CSemanticProgram> Program = GetSemanticProgram(ISolarisLoadCompilerModule::Get().GetEditorIde());
	const uLang::TSPtr<uLang::CSemanticProgram> AssetDigestProgram = GetSemanticProgram(AssetDigestIde);
	const uLang::CModule* FilterModule = FilterVersePath.IsFilled() && Program ? Program->FindDefinitionByVersePath<uLang::CModule>(FilterVersePath) : nullptr;
	if (FilterVersePath.IsFilled() && (!FilterModule || !FilterModule->GetPackage()))
	{
		UE_LOGF(LogSolarisEditor, Warning, "The Verse path `%ls` that the digests are filtered by does not resolve to a module; the digests are filtered as if by a blank Verse path instead.", *FULangConversionUtils::ULangStrToFString(FilterVersePath));
		FilterVersePath = uLang::CUTF8String();
		FilterModule = nullptr;
	}
	// NOTE: (yiliang.siew) Packages that only Epic-internal code can use are hidden unless the filter module is Epic-internal
	const bool bCullInternalAPIPackages = !FilterModule || !FilterModule->CanAccessEpicInternal();

	// NOTE: (yiliang.siew) Everything written for a different filter Verse path is stale, so forget the fingerprints of what was written
	const FString FilterVersePathString = FULangConversionUtils::ULangStrToFString(FilterVersePath);
	if (!CurrentProjectInfo.FilterVersePath.Equals(FilterVersePathString, ESearchCase::CaseSensitive))
	{
		CurrentProjectInfo.OutputFingerprints.Reset();
		CurrentProjectInfo.FilterVersePath = FilterVersePathString;
	}

	// NOTE: (yiliang.siew) Digest files that are written or already up to date; any other files under the Digests directory are deleted at the end
	TSet<FString> DigestFilesToKeep;
	auto KeepDigestFiles = [&DigestFilesToKeep] AUTORTFM_DISABLE (const FString& DigestFilePath)
	{
		DigestFilesToKeep.Add(FPaths::ConvertRelativePathToFull(DigestFilePath));
		DigestFilesToKeep.Add(FPaths::ConvertRelativePathToFull(DigestFilePath + UTF8_TO_TCHAR(uLang::DigestUtils::DigestSourceMapExt)));
	};
	uLang::SProjectDesc ProjectDesc = uLang::CSourceProjectWriter::GetProjectDesc(*Project);
	ProjectDesc._MaxNumPersistentVars = Verse::CVarMaxNumPersistentVars.GetValueOnAnyThread();
	uLang::SWorkspaceDesc WorkspaceDesc = uLang::CSourceProjectWriter::GetWorkspaceDesc(*Project, VerseProjectFilePathUtf8, uLang::CUTF8String(), ProjectContentDirs);

	// Maps project indices to workspace indices
	TArray<int32> ProjectWorkspaceIndexMap;
	ProjectWorkspaceIndexMap.Init(-1, ProjectDesc._Packages.Num());
	for (int32 ProjectIndex = 0; ProjectIndex < ProjectDesc._Packages.Num(); ++ProjectIndex)
	{
		if (!ProjectDesc._Packages[ProjectIndex]._Desc)
		{
			continue;
		}
		const uLang::CUTF8String& ProjectDirPath = ProjectDesc._Packages[ProjectIndex]._Desc->_DirPath;
		ProjectWorkspaceIndexMap[ProjectIndex] = WorkspaceDesc._Folders.IndexOfByPredicate(
			[&ProjectDirPath](const uLang::SWorkspacePackageRef& Folder) { return Folder._DirPath == ProjectDirPath; });
	}

	auto IsWritableSourcePackage = [Filesystem] AUTORTFM_DISABLE (const uLang::SPackageRef& PackageRef, const uLang::CSourcePackage& SourcePackage)
	{
		return !PackageRef._ReadOnly && uLang::DigestUtils::DoesPackageHaveSourceAvailable(SourcePackage, *Filesystem.Get());
	};

	// If to hide a package based on public API visibility or whether the package has source available.
	auto ShouldHide = [bShouldAmalgamateDigests, bCullInternalAPIPackages, &Filesystem, &IsWritableSourcePackage] AUTORTFM_DISABLE (const uLang::SPackageRef& PackageRef, const uLang::CSourcePackage& SourcePackage)
	{
		// NOTE: (yiliang.siew) If a package has source available, don't amalgamate or hide it.
		if (!bShouldAmalgamateDigests && IsWritableSourcePackage(PackageRef, SourcePackage))
		{
			return false;
		}

		// If there's no descriptor, cull it
		if (!PackageRef._Desc)
		{
			return true;
		}

		const uLang::SPackageDesc& Desc = *PackageRef._Desc;

		// Allow all user packages
		if (Desc._Settings._VerseScope == uLang::Cases<uLang::EVerseScope::PublicUser, uLang::EVerseScope::InternalUser>)
		{
			return false;
		}

		// NOTE: (yiliang.siew) Hide internal packages if they are inaccessible from the filter scope
		if (bCullInternalAPIPackages && Desc._Settings._VerseScope == uLang::EVerseScope::InternalAPI)
		{
			return true;
		}

		return false;
	};

	// Build a fast lookup table for packages that are hidden
	// Maps from unamalgamated package name to amalgamated package name, empty string means it should be hidden
	uLang::TMap<uLang::CUTF8String, uLang::CUTF8String> HiddenPackageNames;
	for (int32_t Index = 0; Index < ProjectDesc._Packages.Num(); ++Index)
	{
		const uLang::CSourcePackage& Package = *Project->_Packages[Index]._Package;
		uLang::SPackageRef& PackageRef = ProjectDesc._Packages[Index];
		if (ShouldHide(PackageRef, Package))
		{
			HiddenPackageNames.Insert(Package.GetName().ToStringView(), "");
		}
	}

	// Skip "Built-in Digests" if there's no VRI's to amalgamate (NumVRIsToAmalgamate checks 'verse.ShowBuiltInSource' to return 0)
	const bool bShowBuiltInSource = uLang::NumVRIsToAmalgamate() == 0;
	if (!bShowBuiltInSource)
	{
		WorkspaceDesc._Folders.Add({._Name = "Built-in Digests", ._DirPath = FULangConversionUtils::FStringToULangStr(BuiltInDigestsPath)});
	}

	const uLang::VRIToAmalgamate* VRIsToAmalgamate = uLang::GetVRIsToAmalgamate();
	uLang::CUTF8String AmalgamatedDigestVRI;

	// NOTE: (yiliang.siew) Prefix the digest text with boilerplate.
	const uLang::CUTF8String BuildVersionId = FULangConversionUtils::FStringToULangStr(FString(FApp::GetBuildVersion()));
	const uLang::CUTF8String ViewingAsVersePath = FilterVersePath.IsFilled() ? FilterVersePath : uLang::CUTF8String("(Only universally-public definitions are shown)");
	const uLang::CUTF8String HeaderText(EPIC_FILTERED_DIGEST_HEADER_COMMENT, ViewingAsVersePath.AsCString(), BuildVersionId.AsCString());

	if (bWriteUnfilteredDigests)
	{
		const FString NoticeFilePath = UnfilteredDigestsPath / TEXT("DO_NOT_MODIFY.txt");
		const uLang::CUTF8String NoticeText(EPIC_PRIVATE_DIGESTS_NOTICE, BuildVersionId.AsCString());
		if (FFileHelper::SaveStringToFile(
				*FULangConversionUtils::ULangStrToFString(NoticeText),
				*NoticeFilePath,
				FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
				&IFileManager::Get(),
				EFileWrite::FILEWRITE_EvenIfReadOnly))
		{
			Filesystem->SetReadOnly(FULangConversionUtils::FStringToULangStr(NoticeFilePath).AsCString(), true);
		}
		else
		{
			UE_LOGF(LogSolarisEditor, Warning, "Failed to save the private digests notice: %ls!", *NoticeFilePath);
		}
		DigestFilesToKeep.Add(FPaths::ConvertRelativePathToFull(NoticeFilePath));
		if (!bWriteOnlyUserAssetDigests)
		{
			CurrentProjectInfo.DigestSettingsByPackage.Reset();
		}
	}

	IFileManager& FileManager = IFileManager::Get();
	const FString DefaultDigestsDirectory = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultVerseDigestsDir(*ProjectName));

	auto GetPackageDigestFilePath = [&BuiltInDigestsPath] AUTORTFM_DISABLE (const uLang::CSourcePackage& Package)
	{
		// NOTE: (yiliang.siew) The snippet path was baked at digest-generation time using
		// `FApp::GetProjectName()` for any engine/plugin/built-in package (see
		// `SolarisBpVmAssembler.cpp::GenerateDigestForPackage`). For UEFN-opened projects (e.g. `MyProjectG`)
		// that resolves to "FortniteGame", which doesn't match the per-project `BuiltInDigestsPath` the
		// workspace points at. Recompute against the current `ProjectName` so each project gets its own copy of
		// the per-package built-in digests under its own `Digests/BuiltIn` folder.
		const FString BakedBuiltInDigestsPath = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultBuiltInVerseDigestsDir(FApp::GetProjectName()));
		FString PackageDigestFilePath = FULangConversionUtils::ULangStrToFString(Package._Digest->_Snippet->GetPath());
		PackageDigestFilePath.ReplaceInline(*BakedBuiltInDigestsPath, *BuiltInDigestsPath);
		return PackageDigestFilePath;
	};

	auto GetUnfilteredDigestFilePath = [&UnfilteredDigestsPath, &GetPackageDigestFilePath] AUTORTFM_DISABLE (const uLang::CSourcePackage& Package)
	{
		return UnfilteredDigestsPath
			/ FULangConversionUtils::ULangStrToFString(Package.GetName()).Replace(TEXT("/"), TEXT("-"))
			/ FPaths::GetCleanFilename(GetPackageDigestFilePath(Package));
	};

	auto MakeUnfilteredDigestSource = [&GetUnfilteredDigestFilePath] AUTORTFM_DISABLE (const uLang::CSourcePackage& Package, const uLang::CUTF8String& UnfilteredDigestCode)
	{
		return FVerseDigestSourceMapSource{
			.Path = GetUnfilteredDigestFilePath(Package),
			.Text = UnfilteredDigestCode,
			.VersePath = Package.GetSettings()._VersePath};
	};

	// NOTE: (yiliang.siew) Write one filtered digest per VRI and Verse version that amalgamates all the packages under that VRI
	if (EnumHasAnyFlags(WriteFlags, uLang::DigestUtils::EDigestWriteFlags::AmalgamateDigests) 
		&& !bWriteOnlyUserAssetDigests)
	{
		for (int Index = 0; Index < uLang::NumVRIsToAmalgamate(); ++Index)
		{
			const uLang::VRIToAmalgamate& VRI = VRIsToAmalgamate[Index];
			bool bFoundAnyPackagesToAmalgamate = false;
			for (uint32_t VerseVersion = Verse::Version::Minimum; VerseVersion <= Verse::Version::Maximum; ++VerseVersion)
			{
				// Call to generate amalgamated digests
				uLang::CUTF8String AmalgamatedDigestFilePath;
				uLang::CUTF8String AmalgamatedDigestText;
				const int32_t NumPackagesAmalgamated = uLang::DigestUtils::CreateAmalgamatedDigestsPackages(
					Project,
					Program,
					FilterVersePath,
					FULangConversionUtils::FStringToULangStr(BuiltInDigestsPath),
					VRI.RootVRI,
					VRI.DigestBaseName,
					VerseVersion,
					bShouldAmalgamateDigests,
					HeaderText,
					HiddenPackageNames,
					AmalgamatedDigestFilePath,
					AmalgamatedDigestText,
					*Filesystem.Get());
				if (NumPackagesAmalgamated)
				{
					bFoundAnyPackagesToAmalgamate = true;
				}

				if (!AmalgamatedDigestFilePath.IsEmpty())
				{
					const FString AmalgamatedFilePath = FULangConversionUtils::ULangStrToFString(AmalgamatedDigestFilePath);
					KeepDigestFiles(AmalgamatedFilePath);

					// NOTE: (yiliang.siew) Write the source map from the amalgamated digest to the unfiltered digests of the packages it amalgamates
					if (bWriteUnfilteredDigests)
					{
						FString AmalgamatedPackageName = FPaths::GetCleanFilename(AmalgamatedFilePath);
						AmalgamatedPackageName.RemoveFromEnd(TEXT(".digest.verse"));
						TArray<FVerseDigestSourceMapSource> Sources;
						for (const uLang::CSourceProject::SPackage& ProjectPackage : Project->_Packages)
						{
							const uLang::CSourcePackage& Package = *ProjectPackage._Package;
							const uLang::CUTF8String* AmalgamatedInto = HiddenPackageNames.Find(Package.GetName());
							if (!AmalgamatedInto
								|| FULangConversionUtils::ULangStrToFString(*AmalgamatedInto) != AmalgamatedPackageName
								|| !Package._Digest.IsSet())
							{
								continue;
							}
							if (const uLang::TOptional<uLang::CUTF8String> UnfilteredDigestCode = Package._Digest->_Snippet->GetText())
							{
								Sources.Add(MakeUnfilteredDigestSource(Package, *UnfilteredDigestCode));
							}
						}
						WriteDigestSourceMap(*Filesystem.Get(), AmalgamatedFilePath, AmalgamatedDigestText, VRI.RootVRI, MoveTemp(Sources));
					}
				}
			}

			if (!bFoundAnyPackagesToAmalgamate)
			{
				UE_LOGF(LogSolarisEditor, Display, "No amalgamated digests were generated for the requested VRI: %ls on the project %ls.", *FULangConversionUtils::ULangStrToFString(VRI.RootVRI), *FULangConversionUtils::ULangStrToFString(Project->GetName()));
			}
		}
	}

	if (EnumHasAnyFlags(WriteFlags, uLang::DigestUtils::EDigestWriteFlags::WriteDigests))
	{
		// Create subdirectories with a digest each and patch up the project descriptor accordingly
		for (int32_t Index = 0; Index < ProjectDesc._Packages.Num(); ++Index)
		{
			const uLang::CSourcePackage& Package = *Project->_Packages[Index]._Package;
			uLang::SPackageRef& PackageRef = ProjectDesc._Packages[Index];
			const bool bShouldIncludePackageSource = bShowBuiltInSource && IsWritableSourcePackage(PackageRef, Package);
			const uLang::ISourceSnippet* UnfilteredDigest = Package._Digest.IsSet() ? Package._Digest->_Snippet.Get() : nullptr;
			const uLang::TOptional<uLang::CUTF8String> UnfilteredDigestCode = UnfilteredDigest ? UnfilteredDigest->GetText() : uLang::EResult::Unspecified;

			if (!PackageRef._Desc)
			{
				// This package is defined via a vpackage file which is currently not supported
				// This is an error since we cannot do the right thing here
				return false;
			}

			// User source packages may not have a digest generated (i.e. if they have semantic errors, digest generation for the package is skipped), so don't prune them unnecessarily.
			if (!UnfilteredDigestCode
				&& PackageRef._Desc->_Settings._VerseScope != uLang::EVerseScope::PublicUser
				&& PackageRef._Desc->_Settings._VerseScope != uLang::EVerseScope::InternalUser)
			{
				// No digest, means we cannot do anything
				continue;
			}

			EVersePackageType PackageType = Verse::FPackageName::GetPackageType(UTF8_TO_TCHAR(*Package.GetName()));
			
			auto IsPackageEditable = [] AUTORTFM_DISABLE (const uLang::CSourcePackage& InPackage)
			{
				ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
				TSharedPtr<ISolarisIde> EditorIde = CompilerModule.GetEditorIde();
				if (ensureMsgf(EditorIde, TEXT("The Solaris editor instance should have been initialized by this point!")))
				{
					const TSharedPtr<ISolarisRuntime> SolarisRuntime = EditorIde->GetRuntime();
					if (ensureMsgf(SolarisRuntime, TEXT("The Solaris runtime should have been initialized by this point!")))
					{
						return !(SolarisRuntime->IsCompiled(FULangConversionUtils::ULangStrToFName(InPackage.GetName())) == Verse::EVersePackageCompiled::Loaded);
					}
				}
				return true; // default to source
			};

			if (PackageRef._Desc->_Settings._VerseScope == uLang::Cases<uLang::EVerseScope::PublicUser, uLang::EVerseScope::InternalUser>)
			{
				// NOTE: (yiliang.siew) We write the digest for a user-scoped package only when:
				// 1. The package itself contains the asset manifest - because we want the asset digest and this is what will write it to disk.
				// 2. The user package is in the "cooked" state - which means that we need a digest for it to make its API visible for use.
				const bool bShouldWritePackageDigest = (PackageType == EVersePackageType::Content && !IsPackageEditable(Package)) || PackageType == EVersePackageType::Assets;
				if (!bShouldWritePackageDigest)
				{
					// Other user packages should be in Source mode, even if they were built as External due to incremental/fingerprinting.
					// (If a compat constraint package makes its way here, it should be left alone.)
					if (PackageRef._Desc->_Settings._Role == uLang::EPackageRole::External)
					{
						PackageRef._Desc->_Settings._Role = uLang::EPackageRole::Source;
					}
					continue;
				}
			}
			else
			{
				// If it's not from the user and we want OnlyUserAssetDigests then we skip it
				if (EnumHasAnyFlags(WriteFlags, uLang::DigestUtils::EDigestWriteFlags::OnlyUserAssetDigests))
				{
					continue;
				}
				if (bShouldIncludePackageSource && PackageRef._Desc->_Settings._Role == uLang::EPackageRole::External)
				{
					// downgrade to Source when the package has real source on disk
					// and was marked as External due to incremental/fingerprinting
					PackageRef._Desc->_Settings._Role = uLang::EPackageRole::Source;
				}
				if (bShowBuiltInSource)
				{
					// we have source for all APIs so no need to write any API digest to disk
					continue;
				}
			}

			if (!UnfilteredDigestCode)
			{
				continue;
			}

			const FString PackageDigestFilePath = GetPackageDigestFilePath(Package);
			const FString PackageDigestDirectory = FPaths::GetPath(PackageDigestFilePath);
			const FString UnfilteredDigestFilePath = GetUnfilteredDigestFilePath(Package);
			const bool bShowsFilteredDigest = !HiddenPackageNames.Contains(Package.GetName());

			// NOTE: (yiliang.siew) The digest files are up to date if the package has the same fingerprint as when they were written and they still exist
			const FString PackageKey = FULangConversionUtils::ULangStrToFString(Package.GetName());
			const uLang::TOptional<uLang::CUTF8String> AssetManifestText = bWriteUnfilteredDigests ? GetAssetManifestText(Package) : uLang::EResult::Unspecified;
			TArray<uLang::FSolFingerprint> PackageFingerprints{GetFingerprintForPackageWithDigest(Package)};
			const bool bUpToDate = AreFingerprintsUnchanged(CurrentProjectInfo.OutputFingerprints.Find(PackageKey), PackageFingerprints)
				&& (!bWriteUnfilteredDigests || FileManager.FileExists(*UnfilteredDigestFilePath))
				&& (!bShowsFilteredDigest || FileManager.FileExists(*PackageDigestFilePath));

			bool bWroteFilteredDigest = false;
			if (bUpToDate)
			{
				bWroteFilteredDigest = bShowsFilteredDigest;
			}
			else
			{
				CurrentProjectInfo.OutputFingerprints.Remove(PackageKey);

				// NOTE: (yiliang.siew) Generate and write the filtered digest, from the asset digest build for Assets packages
				uLang::CUTF8String FilteredDigestText;
				if (bShowsFilteredDigest)
				{
					const bool bUseAssetDigestProgram = PackageType == EVersePackageType::Assets
						&& AssetDigestProgram.IsValid()
						&& AssetDigestProgram->GetIrProject().IsValid()
						&& AssetDigestProgram->GetIrProject()->FindPackageByName(Package.GetName());
					const uLang::CUTF8String* DigestNotes = PackageType == EVersePackageType::Assets ? ISolarisModule::Get().GetRuntime()->GetDigestNotes(FULangConversionUtils::ULangStrToFName(Package.GetName())) : nullptr;
					const uLang::TOptional<uLang::CSourcePackage::SVersionedDigest> FilteredDigest = uLang::DigestUtils::GetDigestToWrite(Package, bUseAssetDigestProgram ? AssetDigestProgram : Program, FilterVersePath, DigestNotes);
					const uLang::TOptional<uLang::CUTF8String> MaybeFilteredDigestCode = FilteredDigest.IsSet() ? FilteredDigest->_Snippet->GetText() : uLang::EResult::Unspecified;
					if (MaybeFilteredDigestCode)
					{
						FilteredDigestText = uLang::CUTF8String("%s\n%s", HeaderText.AsCString(), MaybeFilteredDigestCode->AsCString());
						if (!WriteDigestFile(*Filesystem.Get(), PackageDigestFilePath, FilteredDigestText))
						{
							return false;
						}
						bWroteFilteredDigest = true;
					}
				}
				// NOTE: (yiliang.siew) Delete a filtered digest left behind by an earlier write
				if (!bWroteFilteredDigest)
				{
					FileManager.Delete(*PackageDigestFilePath, /*RequireExists*/ false, /*EvenReadOnly*/ true, /*Quiet*/ true);
					FileManager.Delete(*(PackageDigestFilePath + UTF8_TO_TCHAR(uLang::DigestUtils::DigestSourceMapExt)), /*RequireExists*/ false, /*EvenReadOnly*/ true, /*Quiet*/ true);
				}

				// NOTE: (yiliang.siew) Write the unfiltered digest, and the source map from the filtered digest to it and to the asset manifest
				if (bWriteUnfilteredDigests)
				{
					if (!WriteDigestFile(*Filesystem.Get(), UnfilteredDigestFilePath, *UnfilteredDigestCode))
					{
						return false;
					}
					if (bWroteFilteredDigest)
					{
						TArray<FVerseDigestSourceMapSource> Sources;
						Sources.Add(MakeUnfilteredDigestSource(Package, *UnfilteredDigestCode));
						if (AssetManifestText)
						{
							Sources.Add({.Path = GetAssetManifestFilePath(ProjectName, Package), .Text = *AssetManifestText, .VersePath = Package.GetSettings()._VersePath});
						}
						WriteDigestSourceMap(
							*Filesystem.Get(),
							PackageDigestFilePath,
							FilteredDigestText,
							Package.GetSettings()._VersePath,
							MoveTemp(Sources));
					}
				}
				if (!PackageFingerprints.Contains(uLang::FSolFingerprint::Zero))
				{
					CurrentProjectInfo.OutputFingerprints.Add(PackageKey, MoveTemp(PackageFingerprints));
				}
			}

			if (bWroteFilteredDigest)
			{
				KeepDigestFiles(PackageDigestFilePath);
			}

			// NOTE: (yiliang.siew) Compile against the unfiltered digest, and remember where the filtered digest that navigation should land in is
			FString CompiledDigestDirectory = PackageDigestDirectory;
			if (bWriteUnfilteredDigests)
			{
				DigestFilesToKeep.Add(FPaths::ConvertRelativePathToFull(UnfilteredDigestFilePath));
				CompiledDigestDirectory = FPaths::GetPath(UnfilteredDigestFilePath);

				FString FilteredDigestFilePath;
				if (bWroteFilteredDigest)
				{
					FilteredDigestFilePath = PackageDigestFilePath;
				}
				else if (const uLang::CUTF8String* AmalgamatedName = HiddenPackageNames.Find(Package.GetName()); AmalgamatedName && AmalgamatedName->IsFilled())
				{
					const FString AmalgamatedNameString = FULangConversionUtils::ULangStrToFString(*AmalgamatedName);
					FilteredDigestFilePath = BuiltInDigestsPath / AmalgamatedNameString / (AmalgamatedNameString + TEXT(".digest.verse"));
				}
				CurrentProjectInfo.DigestSettingsByPackage.Add(PackageKey, {.UnfilteredDigestFilePath = UnfilteredDigestFilePath, .FilteredDigestFilePath = MoveTemp(FilteredDigestFilePath)});
			}
			else if (!bWroteFilteredDigest)
			{
				continue;
			}

			// If there is no source code present, or this is a cooked build
			// point the file and directory of this package to the digest location instead
			if (!bShouldIncludePackageSource)
			{
				PackageRef._Desc->_DirPath = FULangConversionUtils::FStringToULangStr(CompiledDigestDirectory);
				PackageRef._Desc->_Settings._Role = uLang::EPackageRole::External;
				if (!bWroteFilteredDigest)
				{
					continue;
				}
				Package._Digest->_Snippet->SetPath(FULangConversionUtils::FStringToULangStr(PackageDigestFilePath));
				int32 WorkspaceIndex = ProjectWorkspaceIndexMap[Index];
				if (WorkspaceIndex >= 0)
				{
					const uLang::CUTF8String* DigestBaseName = nullptr;
					for (int IndexVRI = 0; IndexVRI < uLang::NumVRIsToAmalgamate(); ++IndexVRI)
					{
						const uLang::VRIToAmalgamate& VRI = VRIsToAmalgamate[IndexVRI];
						const uLang::CUTF8String VersePath = PackageRef._Desc->_Settings._VersePath;
						if (VersePath.ToStringView().StartsWith(VRI.RootVRI))
						{
							DigestBaseName = &VRI.DigestBaseName;
							break;
						}
					}

					WorkspaceDesc._Folders[WorkspaceIndex]._DirPath = FULangConversionUtils::FStringToULangStr(DigestBaseName ? FPaths::GetPath(PackageDigestDirectory) : PackageDigestDirectory);
					if (DigestBaseName)
					{
						WorkspaceDesc._Folders[WorkspaceIndex]._VersePath = *DigestBaseName;
					}
				}
			}
		}

		// NOTE: (yiliang.siew) Delete the digest files that were not written or kept this time
		if (!bWriteOnlyUserAssetDigests)
		{
			DeleteStaleFiles(DefaultDigestsDirectory, DigestFilesToKeep);
		}
	}

	if (!bShowBuiltInSource && EnumHasAnyFlags(WriteFlags, uLang::DigestUtils::EDigestWriteFlags::WriteMemoryPackages))
	{
		ensure(ProjectDesc._Packages.Num() == Project->_Packages.Num());

		// Mark in-memory digests as external as we don't have API source available
		for (int32_t Index = 0; Index < ProjectDesc._Packages.Num(); ++Index)
		{
			const uLang::CSourcePackage& Package = *Project->_Packages[Index]._Package;

			if (Package.GetOrigin() != uLang::CSourcePackage::Memory)
			{
				continue;
			}

			if (Package._Digest)
			{
				// Since we don't have write access to the Epic API source, we force the package
				// to be external. This prevents the case where dynamic asset packages
				// get stuck in an in-between state with on-disk code, but then also a
				// digest. When that happens, the compiler accepts the code normally, but
				// the LSP can't resolve the asset symbols (see SOL-3880)
				uLang::SPackageRef& PackageRef = ProjectDesc._Packages[Index];
				PackageRef._Desc->_Settings._Role = uLang::EPackageRole::External;
			}
		}
	}

	// NOTE: (yiliang.siew) Write the asset manifest of each Assets package whose owner package is compiled from source, and compile the
	// Assets package from it too so that the two packages have the same role
	TArray<int32> WorkspaceFoldersToRemove;
	if (bWriteUnfilteredDigests)
	{
		TSet<FString> AssetManifestFilesToKeep;
		for (int32_t Index = 0; Index < ProjectDesc._Packages.Num(); ++Index)
		{
			const uLang::CSourcePackage& Package = *Project->_Packages[Index]._Package;
			uLang::SPackageRef& PackageRef = ProjectDesc._Packages[Index];
			const uLang::TOptional<uLang::CUTF8String> AssetManifestText = GetAssetManifestText(Package);
			if (!PackageRef._Desc || !AssetManifestText)
			{
				continue;
			}

			// NOTE: (yiliang.siew) Skip Assets packages whose owner package stays external; they stay external too
			// Asset-only writes don't have the owner package, so they update the asset manifests that the last full write wrote
			const FString AssetManifestFilePath = GetAssetManifestFilePath(ProjectName, Package);
			const uLang::CUTF8String OwnerName = FULangConversionUtils::FStringToULangStr(Verse::FPackageName::GetMountPointName(UTF8_TO_TCHAR(*Package.GetName())));
			const uLang::SPackageRef* OwnerRef = ProjectDesc._Packages.FindByPredicate([&OwnerName](const uLang::SPackageRef& Ref) { return Ref._Desc && Ref._Desc->_Name == OwnerName; });
			const bool bOwnerIsSource = OwnerRef
				? OwnerRef->_Desc->_Settings._Role == uLang::EPackageRole::Source
				: bWriteOnlyUserAssetDigests && FileManager.FileExists(*AssetManifestFilePath);
			if (!bOwnerIsSource)
			{
				continue;
			}

			// NOTE: (yiliang.siew) Write the asset manifest unless the one on disk is already up to date
			const FString AssetManifestKey = FPaths::ConvertRelativePathToFull(AssetManifestFilePath);
			TArray<uLang::FSolFingerprint> AssetManifestFingerprints{Package.GetFingerprint()};
			if (!AreFingerprintsUnchanged(CurrentProjectInfo.OutputFingerprints.Find(AssetManifestKey), AssetManifestFingerprints) || !FileManager.FileExists(*AssetManifestFilePath))
			{
				CurrentProjectInfo.OutputFingerprints.Remove(AssetManifestKey);
				if (!FFileHelper::SaveStringToFile(
						*FULangConversionUtils::ULangStrToFString(*AssetManifestText),
						*AssetManifestFilePath,
						FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
						&FileManager,
						EFileWrite::FILEWRITE_EvenIfReadOnly))
				{
					UE_LOGF(LogSolarisEditor, Error, "Failed to save asset manifest: %ls!", *AssetManifestFilePath);
					continue;
				}
				Filesystem->SetReadOnly(FULangConversionUtils::FStringToULangStr(AssetManifestFilePath).AsCString(), true);
				if (!AssetManifestFingerprints.Contains(uLang::FSolFingerprint::Zero))
				{
					CurrentProjectInfo.OutputFingerprints.Add(AssetManifestKey, MoveTemp(AssetManifestFingerprints));
				}
			}
			AssetManifestFilesToKeep.Add(AssetManifestKey);

			// NOTE: (yiliang.siew) Point the package at the asset manifest as source
			PackageRef._Desc->_DirPath = FULangConversionUtils::FStringToULangStr(FPaths::GetPath(AssetManifestFilePath));
			PackageRef._Desc->_Settings._Role = uLang::EPackageRole::Source;
		}

		// NOTE: (yiliang.siew) Delete the asset manifests of packages that are no longer compiled from them
		if (!bWriteOnlyUserAssetDigests)
		{
			DeleteStaleFiles(ProjectDirectoryPath / TEXT("Assets"), AssetManifestFilesToKeep);
		}
	}

	// NOTE: (yiliang.siew) Hide hidden packages from the workspace, and API-scope packages when their source isn't on disk
	// so they're surfaced via "Built-in Digests" instead.
	for (int32_t Index = 0; Index < ProjectDesc._Packages.Num(); ++Index)
	{
		const uLang::SPackageRef& PackageRef = ProjectDesc._Packages[Index];
		const int32 WorkspaceIndex = ProjectWorkspaceIndexMap[Index];
		const uLang::CUTF8String* HiddenAmalgamatedName = PackageRef._Desc ? HiddenPackageNames.Find(PackageRef._Desc->_Name) : nullptr;
		const bool bIsHidden = HiddenAmalgamatedName && HiddenAmalgamatedName->IsEmpty();
		const bool bIsApiScope = PackageRef._Desc
			&& (PackageRef._Desc->_Settings._VerseScope == uLang::EVerseScope::PublicAPI
				|| PackageRef._Desc->_Settings._VerseScope == uLang::EVerseScope::InternalAPI);

		if ((bIsHidden || (!bShowBuiltInSource && bIsApiScope)) && WorkspaceIndex >= 0)
		{
			WorkspaceFoldersToRemove.AddUnique(WorkspaceIndex);
		}
	}

	WorkspaceFoldersToRemove.Sort([](int32 A, int32 B) { return A > B; });
	for (const int32 FolderIndex : WorkspaceFoldersToRemove)
	{
		WorkspaceDesc._Folders.RemoveAt(FolderIndex);
	}

	// Extract workspace folders for the VerseExplorer v2.0
	CachedWorkspaceFolders.Empty();
	for (const uLang::SWorkspacePackageRef& Folder : WorkspaceDesc._Folders)
	{
		FString FolderName = FULangConversionUtils::ULangStrToFString(Folder._Name);
		FString DirPath = FULangConversionUtils::ULangStrToFString(Folder._DirPath);
		FString VersePath = FULangConversionUtils::ULangStrToFString(Folder._VersePath);

		// Skip sentinel entries and empty paths
		if (FolderName.StartsWith(TEXT("vproject")) || DirPath.IsEmpty())
		{
			continue;
		}

		CachedWorkspaceFolders.Add({FolderName, DirPath, VersePath, Folder._bReadOnly});
	}

	if (bUseVerseExplorer2)
	{
		UpdateVerseExplorerV2();
	}

	// Finally, write project and workspace files
	if (bWriteVerseProjectFile || bWriteVSCodeWorkspaceFile)
	{
		uLang::TSRef<uLang::CDiagnostics> Diagnostics = uLang::TSRef<uLang::CDiagnostics>::New();
		Diagnostics->OnGlitchEvent().Subscribe([] AUTORTFM_DISABLE (const uLang::TSRef<uLang::SGlitch>& Glitch)
			{
				UE_LOGF(LogSolarisEditor, Warning, "%ls", *FULangConversionUtils::ULangStrToFString(Glitch->AsFormattedString()));
			}
		);
		uLang::CSourceProjectWriter Writer(uLang::TSRef<FSolFileSystemBroker>::New(), Diagnostics);

		if (bWriteVerseProjectFile)
		{
			if (!Writer.WriteProjectFile(ProjectDesc, VerseProjectFilePathUtf8))
			{
				UE_LOGF(LogSolarisEditor, Warning, "Failed to write the Verse project file: %ls!", *VerseProjectFilePath);
				return false;
			}
			else
			{
				UE_LOGF(LogSolarisEditor, Verbose, "Wrote Verse project file: %ls", *VerseProjectFilePath);
			}
		}

		if (bWriteVSCodeWorkspaceFile)
		{
			WorkspaceDesc._WorkspaceFilePath = VSCodeWorkspaceFilePathUtf8;
			WorkspaceDesc._AddSettingsFunc = &AddDefaultVSCodeSettings;
			const bool bWritten = Writer.WriteVSCodeWorkspaceFile(WorkspaceDesc, WorkspaceDesc._WorkspaceFilePath);
			if (!bWritten)
			{
				UE_LOGF(LogSolarisEditor, Warning, "Failed to write the VS Code workspace file: %ls!", *VSCodeWorkspaceFilePath);
				return false;
			}
			else
			{
				UE_LOGF(LogSolarisEditor, Verbose, "Wrote VS Code workspace file: %ls", *VSCodeWorkspaceFilePath);
			}
		}
	}

	return true;
}

bool FSolarisEditor::GenerateProjectFiles(const TSharedPtr<ISolarisIde>& AssetDigestIde)
{
	VERSE_ITERATION_SCOPE(SolarisEditor_GenerateProjectFiles);
	const TSharedPtr<ISolIdeSourceProject>& SourceProject = ISolarisLoadCompilerModule::Get().GetSourceProject();

	if (!SourceProject.IsValid())
	{
		return false;
	}
	
	const TSharedRef<ISolIdeSourceProject>& SourceProjectRef = SourceProject.ToSharedRef();
	
	const bool bAmalgamateDigests = Verse::CVarAmalgamateDigests->GetBool();

	uLang::DigestUtils::EDigestWriteFlags WriteFlags =
		uLang::DigestUtils::EDigestWriteFlags::WriteDigests |
		(bAmalgamateDigests ? uLang::DigestUtils::EDigestWriteFlags::AmalgamateDigests : uLang::DigestUtils::EDigestWriteFlags::None) |
		uLang::DigestUtils::EDigestWriteFlags::WriteMemoryPackages |
		uLang::DigestUtils::EDigestWriteFlags::WriteVerseProjectFile |
		uLang::DigestUtils::EDigestWriteFlags::WriteVSCodeWorkspaceFile;

	const bool bWriteSuccess = SerializeSourceProject(SourceProjectRef, WriteFlags, FULangConversionUtils::FStringToULangStr(CurrentProjectInfo.VersePath), AssetDigestIde);
	if (bWriteSuccess)
	{
		VSCodeWorkspaceFilePath = FVersePackagePaths::GetDefaultVSCodeWorkspaceFilePath(*SourceProject->GetProjectName());
		UE_LOGF(LogSolarisEditor, Log, "VS Code workspace file path determined as: %ls", *VSCodeWorkspaceFilePath);
	}
	else
	{
		const FString VerseProjectDirPath = FVersePackagePaths::GetDefaultVerseProjectSavedDir(*SourceProject->GetProjectName());
		UE_LOGF(LogSolarisEditor, Warning, "Failed to generate project files at: %ls", *VerseProjectDirPath);
	}

	return bWriteSuccess;
}

void FSolarisEditor::FindWrittenDigestLocation(const Verse::Vst::Node& Node, FString& InOutFilePath, int32& InOutRow, int32& InOutColumn) const
{
	AutoRTFM::UnreachableIfClosed();

	// NOTE: (yiliang.siew) Find the digest files written for the package the node is in
	const Verse::Vst::Package* VstPackage = Node.GetParentOfType<Verse::Vst::Package>();
	if (!VstPackage)
	{
		return;
	}
	const FPackageDigestSettings* PackageDigestSettings = CurrentProjectInfo.DigestSettingsByPackage.Find(FULangConversionUtils::ULangStrToFString(VstPackage->_Name));
	if (!PackageDigestSettings)
	{
		return;
	}

	// NOTE: (yiliang.siew) Only nodes in the asset manifest file or in the in-memory unfiltered digest are remapped
	const Verse::Vst::Snippet* VstSnippet = Node.GetParentOfType<Verse::Vst::Snippet>();
	const bool bIsAssetManifest = VstSnippet && VstSnippet->_Path.ToStringView().EndsWith(".assets.verse");
	const bool bIsDigest = VstSnippet && VstSnippet->_Path.ToStringView().EndsWith(".digest.verse");
	if (!bIsAssetManifest && !bIsDigest)
	{
		return;
	}
	const uLang::CUTF8String OriginalFilePath = bIsAssetManifest ? VstSnippet->_Path : FULangConversionUtils::FStringToULangStr(PackageDigestSettings->UnfilteredDigestFilePath);

	// NOTE: (yiliang.siew) Prefer the location in the filtered digest that the source map maps it to
	if (!PackageDigestSettings->FilteredDigestFilePath.IsEmpty())
	{
		uLang::TSRef<FSolFileSystemBroker> Filesystem = uLang::TSRef<FSolFileSystemBroker>::New();
		const uLang::CUTF8String FilteredDigestFilePath = FULangConversionUtils::FStringToULangStr(PackageDigestSettings->FilteredDigestFilePath);
		const uLang::CUTF8String SourceMapFilePath("%s%s", FilteredDigestFilePath.AsCString(), uLang::DigestUtils::DigestSourceMapExt);
		uint32 OriginalColumn = static_cast<uint32>(InOutColumn);
		TArray<uint8> OriginalFileBytes;
		if (FFileHelper::LoadFileToArray(OriginalFileBytes, *FULangConversionUtils::ULangStrToFString(OriginalFilePath), FILEREAD_Silent))
		{
			const uLang::UTF8Char* OriginalText = reinterpret_cast<const uLang::UTF8Char*>(OriginalFileBytes.GetData());
			OriginalColumn = ConvertToUTF16Column(uLang::CUTF8StringView(OriginalText, OriginalText + OriginalFileBytes.Num()), static_cast<uint32>(InOutRow), OriginalColumn);
		}
		if (const uLang::TOptional<uLang::STextPosition> FilteredPosition = uLang::DigestUtils::FindFilteredDigestPosition(
				*Filesystem.Get(),
				SourceMapFilePath,
				FilteredDigestFilePath,
				OriginalFilePath,
				uLang::STextPosition{._Row = static_cast<uint32_t>(InOutRow), ._Column = OriginalColumn}))
		{
			InOutFilePath = PackageDigestSettings->FilteredDigestFilePath;
			InOutRow = static_cast<int32>(FilteredPosition->_Row);
			InOutColumn = static_cast<int32>(FilteredPosition->_Column);
			return;
		}
	}

	// NOTE: (yiliang.siew) Otherwise fall back to the location in the unfiltered digest, or to the top of a digest if the asset manifest was not written
	if (!bIsAssetManifest)
	{
		InOutFilePath = PackageDigestSettings->UnfilteredDigestFilePath;
	}
	else if (!FPaths::FileExists(FULangConversionUtils::ULangStrToFString(OriginalFilePath)))
	{
		InOutFilePath = PackageDigestSettings->FilteredDigestFilePath.IsEmpty() ? PackageDigestSettings->UnfilteredDigestFilePath : PackageDigestSettings->FilteredDigestFilePath;
		InOutRow = 0;
		InOutColumn = 0;
	}
}

void FSolarisEditor::InitTopToolbar(UToolMenu* InNewToolMenu)
{
	if (!ensure(InNewToolMenu != nullptr))
	{
		return; 
	}

	// Buttons and tooltips
	static const FText VSCode = LOCTEXT("OpenVSCodeButton", "Open Project in VS Code");
	static const FText VSCodeToolTip = LOCTEXT("OpenVSCodeButtonToolTip", "Open the current project in VS Code");
		
	static const FText VerseExplorer = LOCTEXT("VerseExplorerButton", "Verse Explorer");
	static const FText VerseExplorerToolTip = LOCTEXT("VerseExplorerToolTip", "Open Verse Explorer to manage the Verse project. Options to add, remove and manage files can be accessed by right clicking");
		
	static const FText Log = LOCTEXT("VerseLogButton", "Verse Build Message Log");
	static const FText LogToolTip = LOCTEXT("VerseLogTooltip", "Open Message Log to view Verse errors and build status");
		
	static const FText VisualVerseComposer = LOCTEXT("VisualVerseComposer", "Visual Verse Composer");
	static const FText VisualVerseComposerToolTip = LOCTEXT("VisualVerseComposerToolTip", "Author Verse code visually in Visual Verse Composer");
		
	static const FText BuildVerseScripts = LOCTEXT("BuildVerseScripts", "Compile Verse Code");
	static const FText BuildVerseScriptsToolTip = LOCTEXT("BuildVerseScriptsToolTip", "Compile all Verse code in project and check for errors");

	// Sections	
	static const FName Build = FName(TEXT("Build"));
	static const FName Tools = FName(TEXT("Tools"));

	InNewToolMenu->AddSection(Build, LOCTEXT("BuildSectionText", "Build"));
	{
		const FSolarisEditorCommands& Commands = FSolarisEditorCommands::Get();
		InNewToolMenu->AddMenuEntry(Build,
			FToolMenuEntry::InitMenuEntry(
				Commands.BuildVerse,
				BuildVerseScripts,
				BuildVerseScriptsToolTip,
				FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::BuildScriptsIconStyleName)
			));

		InNewToolMenu->AddMenuEntry(Build,
			FToolMenuEntry::InitMenuEntry(
				TEXT("VerseLog"),
				Log,
				Log,
				FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::VerseLog),
				FUIAction(
					FExecuteAction::CreateLambda([]() {
						FMessageLogModule& MessageLogModule = FModuleManager::LoadModuleChecked<FMessageLogModule>("MessageLog");
						MessageLogModule.OpenMessageLog(TEXT("VerseBuild"));
					}),
					FCanExecuteAction())));
	}

	InNewToolMenu->AddSection(Tools, LOCTEXT("ToolsSectionText", "Tools"));
	{
		FLevelEditorModule& LevelEditorModule = FModuleManager::GetModuleChecked<FLevelEditorModule>("LevelEditor");
		TWeakPtr<FTabManager> WeakLevelEditorTabManager = LevelEditorModule.GetLevelEditorTabManager();
		ensureMsgf(WeakLevelEditorTabManager.IsValid(), TEXT("If a user is loaded into the editor and able to call this via the 'Verse' menu we should be able to get the LevelEditorTabManager."));

		InNewToolMenu->AddMenuEntry(Tools,
			FToolMenuEntry::InitMenuEntry(
				IVersaTilesIde::VisualVerseTabName,
				VerseExplorer,
				VerseExplorerToolTip,
				FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::VerseExplorer),
				FUIAction(
					FExecuteAction::CreateLambda([WeakLevelEditorTabManager]() {
						if (TSharedPtr<FTabManager> LevelEditorTabManager = WeakLevelEditorTabManager.Pin())
						{
							LevelEditorTabManager->TryInvokeTab(FTabId(IVersaTilesIde::VerseExplorerTabName));
						}
					}),
					FCanExecuteAction(),
					FIsActionChecked::CreateLambda([WeakLevelEditorTabManager]() {
						if (TSharedPtr<FTabManager> LevelEditorTabManager = WeakLevelEditorTabManager.Pin())
						{
							if (LevelEditorTabManager->FindExistingLiveTab(FTabId(IVersaTilesIde::VerseExplorerTabName)))
							{
								return true;
							}
						}
						return false;
					})),
				EUserInterfaceActionType::Check
			));

		InNewToolMenu->AddMenuEntry(Tools,
			FToolMenuEntry::InitMenuEntry(
				IVersaTilesIde::VisualVerseEditorTabName,
				VisualVerseComposer,
				VisualVerseComposerToolTip,
				FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::VerseIcon),
				FUIAction(
					FExecuteAction::CreateLambda([]() {
						FGlobalTabmanager::Get()->TryInvokeTab(FTabId(IVersaTilesIde::VisualVerseTabName)); }),
					FCanExecuteAction())
			));

		InNewToolMenu->AddMenuEntry(Tools,
			FToolMenuEntry::InitMenuEntry(
				TEXT("OpenVSCode"),
				VSCode,
				VSCodeToolTip,
				FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::OpenInVerseIcon),
				FUIAction(FExecuteAction::CreateSP(this, &FSolarisEditor::OpenVSCode), FCanExecuteAction())
			));
	}
}

void FSolarisEditor::InitToolMenuData()
{
	// Map UI Commands
	check(FPlayWorldCommands::GlobalPlayWorldActions.IsValid());
	const FSolarisEditorCommands& Commands = FSolarisEditorCommands::Get();
	FPlayWorldCommands::GlobalPlayWorldActions->MapAction(Commands.BuildVerse,
		FExecuteAction::CreateSP(this, &FSolarisEditor::BuildScripts, ISolarisEditorModule::EBuildScriptsInstigator::User),
		FCanExecuteAction::CreateSP(this, &FSolarisEditor::CanBuildScripts));

	// Allow cleanup when module unloads
	FToolMenuOwnerScoped OwnerScoped(this);
	{
		// Application Level Verse toolbar
		{
			const FName Verse = FName(TEXT("Verse"));
			if (UToolMenu* ToolMenu = UToolMenus::Get()->ExtendMenu("LevelEditor.MainMenu"))
			{
				FToolMenuSection& VerseSection = ToolMenu->FindOrAddSection(Verse);

				FToolMenuEntry& VerseSectionEntry =
					VerseSection.AddSubMenu(
						Verse,
						LOCTEXT("VerseMenu", "Verse"),
						LOCTEXT("VerseMenu_ToolTip", "Verse Commands"),
						FNewToolMenuDelegate::CreateSP(this, &FSolarisEditor::InitTopToolbar));

				VerseSectionEntry.InsertPosition = FToolMenuInsert("Help", EToolMenuInsertType::Before);
			}
		}

		// Content Browser context menu
		{
			UToolMenu* Menu = UToolMenus::Get()->ExtendMenu("ContentBrowser.ItemContextMenu.VerseData");
			if (Menu != nullptr)
			{
				FToolMenuSection& Section = Menu->FindOrAddSection("Common");

				TWeakPtr<FSolarisEditor> LocalWeakThis = SharedThis(this);
				Section.AddDynamicEntry("VerseCommands", FNewToolMenuSectionDelegate::CreateLambda([LocalWeakThis](FToolMenuSection& InSection)
					{
						if (LocalWeakThis.IsValid())
						{
							if (const UContentBrowserDataMenuContext_FileMenu* Context = InSection.FindContext<UContentBrowserDataMenuContext_FileMenu>())
							{
								if (Context->SelectedItems.Num() > 0)
								{
									// Get File Path
									FString FilePath;
									Context->SelectedItems[0].GetItemPhysicalPath(FilePath);
									const uLang::CUTF8String FilePathUTF8 = FULangConversionUtils::FStringToULangStr(FilePath);
									InSection.AddEntry(FToolMenuEntry::InitMenuEntry(
										"EditwithVersaTile",
										LOCTEXT("EditwithVersaTile", "Edit with Visual Verse"),
										LOCTEXT("EditWithVersaTileToolTip", "Opens this Verse file in an experimental Visual Verse Composer"),
										FSlateIcon(FAppStyle::GetAppStyleSetName(), "SystemWideCommands.FindInContentBrowser"),
										FUIAction(FExecuteAction::CreateRaw(LocalWeakThis.Pin().Get(), &FSolarisEditor::EditVerseFileInVisualVerse, FilePathUTF8))
									));
								}
							}
						}
					}));
			}
		}

		UToolMenu* AssetsToolBar = UToolMenus::Get()->ExtendMenu("LevelEditor.LevelEditorToolBar.AssetsToolBar");
		FToolMenuSection& Section = AssetsToolBar->FindOrAddSection("Common");

		// 'Open VS Code' toolbar button
		{
			FToolMenuEntry OpenVerseEditorToolbarButton = FToolMenuEntry::InitToolBarButton(
				"OpenInVerseButton",
				FUIAction(FExecuteAction::CreateSP(this, &FSolarisEditor::OpenVSCode), FCanExecuteAction()),
				FText::GetEmpty(),
				LOCTEXT("VerseButtonTooltip.OpenInVerse", "Open the current project in VS Code"),
				FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::OpenInVerseIcon),
				EUserInterfaceActionType::Button
			);
			OpenVerseEditorToolbarButton.StyleNameOverride = "CalloutToolbar";
			Section.AddEntry(OpenVerseEditorToolbarButton);
		}

		Section.AddSeparator(FName());


		// 'Build Verse Scripts' toolbar button
		{
			FToolMenuEntry BuildScriptsToolbarButton = FToolMenuEntry::InitToolBarButton(
				"BuildScriptsButton",
				FUIAction(FExecuteAction::CreateSP(this, &FSolarisEditor::BuildScripts, ISolarisEditorModule::EBuildScriptsInstigator::User), FCanExecuteAction::CreateSP(this, &FSolarisEditor::CanBuildScripts)),
				LOCTEXT("VerseButton.BuildScripts", "Compile Verse"),
				TAttribute<FText>::Create(TAttribute<FText>::FGetter::CreateSP(this, &FSolarisEditor::GetVerseButtonTooltip)),
				BuildScriptsIcon,
				EUserInterfaceActionType::Button
			);
			BuildScriptsToolbarButton.StyleNameOverride = "CalloutToolbar";
			if (!ensureMsgf(CurrentBuildScriptsIcon, TEXT("The Build Scripts Icon should never be null!")))
			{
				CurrentBuildScriptsIcon = &BuildScriptsIcon;
			}
			BuildScriptsToolbarButton.Icon.Bind(TAttribute<FSlateIcon>::FGetter::CreateLambda([this]() { return *CurrentBuildScriptsIcon; }));

			Section.AddEntry(BuildScriptsToolbarButton);
		}
	}
}

FText FSolarisEditor::GetVerseButtonTooltip() const
{
	if (CurrentBuildScriptsIcon == &BuildScriptsLoadingIcon)
	{
		return LOCTEXT("VerseButtonTooltip.BuildInProgress", "Build in progress...");
	}
	else if (CurrentBuildScriptsIcon == &BuildScriptsWarningIcon)
	{
		const int32 NumWarnings = SolBuildNotifications::GetDiagnosticMessageLog()->NumMessages(EMessageSeverity::Warning);
		return FText::Format(LOCTEXT("VerseButtonTooltip.BuiltWithWarnings", "Built with {0} {0}|plural(one=warning,other=warnings)."), NumWarnings);
	}
	else if (CurrentBuildScriptsIcon == &BuildScriptsErrorIcon)
	{
		const int32 NumErrors = SolBuildNotifications::GetDiagnosticMessageLog()->NumMessages(EMessageSeverity::Error);
		return FText::Format(LOCTEXT("VerseButtonTooltip.BuiltWithErrors", "Built with {0} {0}|plural(one=error,other=errors)."), NumErrors);
	}
	else if (CurrentBuildScriptsIcon == &BuildScriptsSuccessIcon)
	{
		return LOCTEXT("VerseButtonTooltip.BuiltSuccessfully", "Built successfully.");
	}
	return LOCTEXT("VerseButtonTooltip.Build", "Compile all Verse code in project");
}

void FSolarisEditor::InvalidateCachedAllVersePackages()
{
	ISolarisModule::Get().InvalidateCachedAllVersePackages();
}

void FSolarisEditor::BuildScripts(const ISolarisEditorModule::EBuildScriptsInstigator BuildInstigator)
{
	ISolarisEditorModule::Get().BuildScripts(BuildInstigator);
}

// Whether the content directory of the Verse package still contains `.verse/.vmodule` files
static bool HasVerseFiles(const FName VersePackageName)
{
	const FString ContentDir = FPackageName::GetContentPathForPackageRoot(WriteToString<64>("/", VersePackageName, "/"));
	return ISolarisModule::Get().IsValidVerseDirectory(ContentDir);
}

void FSolarisEditor::ReleaseRemovedVersePackages()
{
	// A package that got Verse files back is part of the build again
	TArray<FName> VersePackageNames;
	for (const FName VersePackageName : RemovedVersePackageNames)
	{
		if (!HasVerseFiles(VersePackageName))
		{
			VersePackageNames.Add(VersePackageName);
		}
	}
	RemovedVersePackageNames.Reset();
	ISolarisModule::Get().GetRuntime()->ReleasePackage(VersePackageNames);
}

void FSolarisEditor::BuildScriptsOnAssetRegistryVerseFileAction(const FString& VerseFilePath, const EVerseFileAction Action)
{
	FString VerseFileLongPackageName;
	FString FailureReason;
	// NOTE: (yiliang.siew) Allow dots in filenames since Verse files can be of the form `*.*.verse`.
	if (!FPackageName::TryConvertFilenameToLongPackageName(VerseFilePath, VerseFileLongPackageName, &FailureReason, FPackageName::EConvertFlags::AllowDots))
	{
		UE_LOGF(LogSolarisEditor, Warning, "FSolarisEditor::BuildScriptsOnAssetRegistryVerseFileAction: Could not convert VerseFilePath \"%ls\" to LongPackageName! Failure reason: %ls", *VerseFilePath, *FailureReason);
	}
	else
	{
		IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
		auto RebuildOnVerseActionLambda = [this, VerseFileLongPackageName, Action](const FName RegisteredVerseFilePath) {
			if (VerseFileLongPackageName == FPathViews::GetBaseFilenameWithPath(RegisteredVerseFilePath.ToString()))
			{
				if (Action == EVerseFileAction::Removed)
				{
					// Check whether the content directory contains no `.verse/.vmodule` files. 
					// If none are found, release the corresponding verse package to clear any user-generated types 
					// left around as they are not cleared in the case the last `.verse` file is deleted (FORT-632573).
					// The release waits for the build to succeed, as a package that refers to it must be rebuilt without it
					// first, and a package that fails to rebuild keeps referring to it.
					//
					// Note: The verse package name in the runtime corresponds to the root of the LongPackageName.
					const FName VersePackageName(FPackageName::SplitPackageNameRoot(VerseFileLongPackageName, nullptr));
					if (!HasVerseFiles(VersePackageName))
					{
						RemovedVersePackageNames.Add(VersePackageName);
					}
				}
				BuildScripts();
				IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
				switch (Action)
				{
					case EVerseFileAction::Added:
						AssetRegistry.OnVerseAdded().Remove(BuildOnVerseFileAddedHandle);
						break;
					case EVerseFileAction::Removed:
						AssetRegistry.OnVerseRemoved().Remove(BuildOnVerseFileRemovedHandle);
						break;
					default:
						break;
				}
			}
		};

		// (jcotton) If for some reason we are adding a new handle when one already exists make sure to unbind the previous one. 
		// A new one being bound means a build is going to be triggered regardless so we don't need to preserve the previous one.
		// This could lead to some funky behaviour if multiple file are added/removed at once as we have no guarantee the one
		// with the bound build-call would be registered AFTER all the other added/removed files have been registered.
		// 
		// TODO: Make this support multiple files being added at once (UEFN/VE doesn't have UI for this atm) in where it waits 
		// to make sure ALL files added/removed have been registered/unregistered before compiling. Didn't implement right away
		// as I was concerned it would be very inefficient if done without some thought (ie: binding X delegates to the Asset Registry,
		// caching & tracking each one, finding->un-caching->un-binding each one, then compiling once all X have returned). It may be 
		// better to look into why ticking the Directory Watcher & Asset Registry wasn't working as that would be preferable for batch operations.
		switch (Action)
		{
			case EVerseFileAction::Added: 
				AssetRegistry.OnVerseAdded().Remove(BuildOnVerseFileAddedHandle);
				BuildOnVerseFileAddedHandle = AssetRegistry.OnVerseAdded().AddLambda(RebuildOnVerseActionLambda);
				break;
			case EVerseFileAction::Removed:
				AssetRegistry.OnVerseRemoved().Remove(BuildOnVerseFileRemovedHandle);
				BuildOnVerseFileRemovedHandle = AssetRegistry.OnVerseRemoved().AddLambda(RebuildOnVerseActionLambda);
				break;
			default:
				break;
		}
	}
}

void FSolarisEditor::PromptWithVerseTemplates(FString& FileName, FString& FileContents) const
{
	FVerseTemplateDialogOutput Output;
	
	if (!SVerseTemplateDialog::Show(LOCTEXT("CreateVerseScriptTitle", "Create Verse Script"), FVerseTemplateDialogOptions(), Output))
	{
		return;
	}
	
	FileName = Output.BaseFilename;
	FileContents = Output.FileContent; 
}

void FSolarisEditor::OpenVSCode()
{
	ISolarisEditorModule::Get().OpenCurrentVSCodeWorkspace();
}

void FSolarisEditor::ResetBuildScriptsIcon()
{
	CurrentBuildScriptsIcon = &BuildScriptsIcon;
}

void FSolarisEditor::UpdateVerseExplorerV2()
{
	if (VerseExplorers.IsEmpty())
	{
		return;
	}

	TArray<FString> ContentDirStrings;
	ContentDirStrings.Reserve(ProjectContentDirs.Num());
	for (const uLang::CUTF8String& Dir : ProjectContentDirs)
	{
		ContentDirStrings.Add(FULangConversionUtils::ULangStrToFString(Dir));
	}

	// Iterate backwards so expired explorers can be dropped in the same pass
	for (int32 ExplorerIndex = VerseExplorers.Num() - 1; ExplorerIndex >= 0; --ExplorerIndex)
	{
		TSharedPtr<SVerseExplorer> Explorer = VerseExplorers[ExplorerIndex].Pin();
		if (!Explorer.IsValid())
		{
			VerseExplorers.RemoveAtSwap(ExplorerIndex);
			continue;
		}

		Explorer->SetProjectName(CurrentProjectInfo.Name);
		Explorer->SetWorkspaceFolders(CachedWorkspaceFolders, ContentDirStrings);
	}
}

void FSolarisEditor::UpdateVersaTilesIde()
{
	// VerseExplorer v2.0 path
	if (bUseVerseExplorer2)
	{
		UpdateVerseExplorerV2();
		return;
	}

	// Legacy path
	if (TSharedPtr<IVersaTilesIde> Ide = VersaTilesIde.Pin())
	{
		Ide->UpdateProjectSourcePath(GenerateProjectFilePath(), ProjectContentDirs);
	}
}

bool FSolarisEditor::CanBuildScripts() const
{
	if (GEditor->bIsSimulatingInEditor || GEditor->PlayWorld)
	{
		return false;
	}
	return ISolarisLoadCompilerModule::Get().HasAllModuleLoadingPhaseCompleted();
}

class FSolarisEditorModule final : public ISolarisEditorModule, public IPIEAuthorizer, public UE::PIE::IOutOfDateAssetCompilation
{
public:
	FSolarisEditorModule();

private:
	//~ Begin IModuleInterface interface
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;
	//~ End IModuleInterface interface

	//~ Begin ISolarisEditorModule interface
	using ISolarisEditorModule::SetCurrentProject;
	virtual void SetCurrentProject(const FVerseEditorProjectInfo& ProjectInfo) override;
	virtual const FVerseEditorProjectInfo& GetCurrentProject() const override { return CurrentProject; }
	virtual FOnCurrentProjectChanged& OnCurrentProjectChanged() override { return OnCurrentProjectChangedEvent; }
	virtual void UpdateVerseIde(const FString& ProjectName, TArray<uLang::CUTF8String> ProjectContentDirs) override;
	virtual FString GetProjectName() const override { return ensure(SolarisEditor) ? SolarisEditor->CurrentProjectInfo.Name : ""; }
	virtual uLang::CUTF8String GetProjectFilePath() const override { return ensure(SolarisEditor) ? SolarisEditor->GenerateProjectFilePath() : ""; }
	virtual TConstArrayView<uLang::CUTF8String> GetProjectContentDirs() const override { return ensure(SolarisEditor) ? SolarisEditor->ProjectContentDirs : TConstArrayView<uLang::CUTF8String>(); }
	virtual FString GetVSCodeWorkspaceFilePath() const override { return ensure(SolarisEditor) ? SolarisEditor->VSCodeWorkspaceFilePath : FString(); }
	virtual void SetVKRestrictiveModeEnabled(bool bEnabled) override;
	virtual bool GetVKRestrictiveModeEnabled() const override;
	virtual void SetValidPermissionRoles(TSet<FString> PermissionRoles) override;
	virtual TSet<FString> GetValidPermissionRoles() const override;
	virtual void SetHasEpicDeveloperPermission(const bool bHasPermission) override;
	virtual bool GetHasEpicDeveloperPermission() const override;
	virtual bool EditVerseFile(const FString& InFilePath, const int32 InLine = 0, const int32 InCharacter = 0) const override;
	virtual bool DiffVerseFilesInVSCode(const FString& InFilePathA, const FString& InFilePathB) const override;
	virtual bool MergeVerseFileInVSCode(const FString& InFilePath, const FString& InBasePath, const FString& InMinePath, const FString& InTheirsPath) const override;
	virtual bool OpenCurrentVSCodeWorkspace() const override;
	virtual TSharedRef<SDockTab> OpenVisualVerseTab(const TSharedPtr<SWindow> OwnerWindow, bool &bSuccess, uLang::EVersaTilesIdeLayout InDisplayType) override;
	virtual TSharedPtr<IVersaTilesIde> GetVisualVerseIDE() override;
	virtual TSharedRef<SVerseExplorer> CreateVerseExplorer() override;
	virtual FString GetVSCodeExecutablePath(bool* bOutIsUserInstall = nullptr) const override;
	virtual FString GetVPLExecutablePath() const override;

	VerseWorkflowProtocol::SExtensionVersionInfoParams GetVerseExtensionVsixInfo() const;
	virtual void OpenVerseClassInCurrentProject(const UClass* VerseClass) const override;
	virtual bool CanOpenVerseClassInCurrentProject(const UClass* VerseClass) const override;
	virtual bool BuildScripts(const EBuildScriptsInstigator BuildInstigator = EBuildScriptsInstigator::Unspecified) override;
	virtual TSharedPtr<FSolBuildResults> BuildScriptsWithResults(const EBuildScriptsInstigator BuildInstigator = EBuildScriptsInstigator::Unspecified) override;
	virtual EBuildScriptsInstigator GetLastBuildScriptsInstigator() const override { return LastBuildScriptsInstigator; }
	virtual TArray<FVerseWorkspaceFolder> GetWorkspaceFolders() const override { return ensure(SolarisEditor) ? SolarisEditor->CachedWorkspaceFolders : TArray<FVerseWorkspaceFolder>(); }
	virtual bool BuildAssetsDigest() override;
	virtual void SuspendVerseClassContentBrowserAliasRebuilds() override;
	virtual void ResumeVerseClassContentBrowserAliasRebuilds() override;
	virtual FPreBuildScriptsEvent& OnPreBuildScripts() override { return OnPreBuildScriptsEvent; }
	virtual FOnBuildScriptsButtonPressed& OnBuildScriptsButtonPressed() override { return OnBuildScriptsButtonPressedEvent; }
	virtual TArray<IVerseEditorAccessor*> GetVerseEditorAccessors() const override;
	virtual IVerseEditorAccessor* GetActiveVerseEditorAccessor() const override;
	virtual bool SetPreferredVerseEditor(FName EditorId) override;
	virtual FVerseEditorOpenResult GetLastVerseFileOpenResult() const override { return LastVerseFileOpenResult; }
	virtual const uLang::TArray<uLang::FSolLocalizationInfo>* GetLocalizationInfo(const uLang::CUTF8String& Name) override;
	virtual const uLang::TArray<uLang::FSolLocalizationInfo>* GetStringInfo(const uLang::CUTF8String& Name) override;
	//~ End ISolarisEditorModule interface

	//~ Begin IPIEAuthorizer interface
	virtual TValueOrError<bool, FText> IsPIEAuthorizedInternal(bool bIsSimulateInEditor) const override;
	virtual TValueOrError<bool, FText> RequestPIEPermissionInternal(bool bIsSimulateInEditor) const override;
	//~ End IPIEAuthorizer interface

	//~ Begin UE::PIE::IOutOfDateAssetCompilation interface
	virtual bool HandleOutOfDateAssets_Internal(const FRequestPlaySessionParams& InPlaySessionParams, TArray<UObject*>& OutAssetsWithErrors) const override;
	//~ End UE::PIE::IOutOfDateAssetCompilation interface
	
	bool OpenVSCodeWithArguments(const TArray<FString> InArguments) const;
	/** Open a file in VS Code with the project workspace. Backs FVisualStudioCodeVerseEditorAccessor. */
	bool OpenVerseFileInVSCode(const FString& InFilePath, const int32 InLine, const int32 InCharacter) const;
	IVerseEditorAccessor* FindVerseEditorAccessor(FName EditorId) const;
	IVerseEditorAccessor* GetDefaultVerseEditorAccessor() const;
	void GetVSCodeInstallerInfo(FVisualStudioCodeInstallerInfo& OutInfo) const;

	/** 
	 * This will check that VS Code and the Verse VS Code extension are installed, and if not, install it for the end-user.
	 * This function can raise UI prompts when invoked.
	 *
	 * @param OutVSCodeInstalledPath 	If VS Code was installed/is already present, this will contain the path to the binary.
	 * 
	 * @return 						`true` if both a valid VS Code installation and Verse VS Code extension installation executed, `false` otherwise.
	 */
	bool CheckVSCodePrerequisitesAndPrompt(FString& OutVSCodeInstalledPath) const;
	
	bool DoReferencesToOutdatedClassesExist();
	bool DoesUserWantToRebuild(const TSet<UVerseClass*>& ActiveDeadClasses, const TSet<UObject*>& AffectedInstances) const;
	void RemoveReferencesToOutdatedClasses(const TSet<UVerseClass*>& DeadClasses, const TSet<UObject*>& DeadInstances, const TSet<UObject*>& DeadTemplateInstances);

	void OnScriptBuildStarted(const TSharedRef<FSolBuildResults>& BuildResults);
	void OnScriptDiagnostic(const TSharedRef<FSolBuildResults>& /*BuildResults*/, const FSolDiagnostic& Diagnostic);
	void OnAssetsDigestDiagnostic(const TSharedRef<FSolBuildResults>& /*BuildResults*/, const FSolDiagnostic& Diagnostic);
	AUTORTFM_DISABLE void OnScriptBuildComplete(const TSharedRef<FSolBuildResults>& BuildResults);
	AUTORTFM_DISABLE void OnAssetDigestBuildComplete(const TSharedRef<FSolBuildResults>& BuildResults, const TSharedPtr<ISolIdeSourceProject>& Project);
	
	/// This callback exists so that it can be triggered from the Visual Verse IDE.
	void OnOpenWithVSCodeRequested(const FString& InFilePath, const int32 InLine, const int32 InCharacter);

	/** Opens .verse files double-clicked in the View Changes window; other files are handled by SourceControlWindowExtender. */
	void OnChangelistFileDoubleClicked(const FString& InFilePath);

	void ShowBuildErrorNotification();
	void ClearBuildErrorNotification();

	TArray<FSolDiagnostic> OnForceLink();

	void OnAllModuleLoadingPhasesComplete();
	void InitializeContentBrowserIntegration();
	void ShutdownContentBrowserIntegration();
	void OnContentPathMounted(const FString& InAssetPath, const FString& InFilesystemPath);
	void OnContentPathDismounted(const FString& InAssetPath, const FString& InFilesystemPath);

	// Respond to VKRestrictiveMode
	void SetContentBrowserIntegrationEnabled(bool bEnable);

	bool IsValidAssetName(const FString& Name, FText* OutErrorMessage);
	void SanitizeName(FString& NameToSanitize);

	bool FindVerseClassLocationInCurrentProject(const UClass* Class, Verse::Vst::TNodePtr<Verse::Vst::Node>& OutNode, FString& OutPath) const;

	TSharedRef<SDockTab> OpenVisualVerseTabCallback(const FSpawnTabArgs& SpawnTabArgs);
	TSharedRef<SDockTab> OpenVerseExplorerTabCallback(const FSpawnTabArgs& SpawnTabArgs);

	void OnUnloadPackages(const TSet<UPackage*> PackagesToUnload);

	TSharedPtr<FSolarisEditor> SolarisEditor;

	TSharedPtr<IAssetTypeActions> VerseClassActions;

	FPreBuildScriptsEvent OnPreBuildScriptsEvent;
	FOnBuildScriptsButtonPressed OnBuildScriptsButtonPressedEvent;
	FVerseEditorProjectInfo CurrentProject;
	FOnCurrentProjectChanged OnCurrentProjectChangedEvent;
	TUniquePtr<FVisualStudioCodeVerseEditorAccessor> VSCodeVerseEditorAccessor;
	TUniquePtr<FCustomCommandLineVerseEditorAccessor> CustomCommandLineVerseEditorAccessor;
	mutable FVerseEditorOpenResult LastVerseFileOpenResult;
	/** The "preferred editor is missing" warning is logged once per session, not on every open. */
	mutable bool bWarnedMissingPreferredVerseEditor = false;

	mutable bool bGeneratedProjectFilesStale = true;
	
	TUniquePtr<FVerseClassAliasManager> VerseAliasManager;

	FDelegateHandle LevelEditorCreatedHandle;
	FDelegateHandle LevelEditorTabManagerChangedHandle;
	FDelegateHandle LevelEditorLayoutExtensionHandle;
	FDelegateHandle UseInsidersVSCodeCVarDelegateHandle;
	FDelegateHandle VerseWorkflowClientConnected;
	FDelegateHandle ChangelistFileDoubleClickedHandle;

	EBuildScriptsInstigator LastBuildScriptsInstigator = EBuildScriptsInstigator::Unspecified;
};

FSolarisEditorModule::FSolarisEditorModule()
	  : SolarisEditor(MakeShared<FSolarisEditor>())
{	
}

void FSolarisEditorModule::StartupModule()
{
	FSolarisEditorCommands::Register();

	SetContentBrowserIntegrationEnabled(true);

	IModularFeatures::Get().RegisterModularFeature(IPIEAuthorizer::GetModularFeatureName(), static_cast<IPIEAuthorizer*>(this));
	IModularFeatures::Get().RegisterModularFeature(UE::PIE::IOutOfDateAssetCompilation::GetModularFeatureName(), static_cast<UE::PIE::IOutOfDateAssetCompilation*>(this));

	// Built-in Verse editors. Other plugins register their own IVerseEditorAccessor; the user picks one in
	// Editor Preferences > Content Editors > Verse.
	VSCodeVerseEditorAccessor = MakeUnique<FVisualStudioCodeVerseEditorAccessor>(
		[this](const FString& FilePath, int32 Line, int32 Column) { return OpenVerseFileInVSCode(FilePath, Line, Column); });
	CustomCommandLineVerseEditorAccessor = MakeUnique<FCustomCommandLineVerseEditorAccessor>();
	IModularFeatures::Get().RegisterModularFeature(IVerseEditorAccessor::GetModularFeatureName(), VSCodeVerseEditorAccessor.Get());
	IModularFeatures::Get().RegisterModularFeature(IVerseEditorAccessor::GetModularFeatureName(), CustomCommandLineVerseEditorAccessor.Get());

	ChangelistFileDoubleClickedHandle = ISourceControlWindowsModule::Get().OnChangelistFileDoubleClicked().AddRaw(this, &FSolarisEditorModule::OnChangelistFileDoubleClicked);

ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();

	// Account for any diagnostics which were logged before we loaded
	TSharedRef<FSolBuildResults> BuildResults = CompilerModule.GetLastResults();
	for (const FSolDiagnostic& LoadDiagnostic : BuildResults->BuildDiagnostics)
	{
		OnScriptDiagnostic(BuildResults, LoadDiagnostic);
	}

	SolarisEditor->OnBuildStartedHandle = CompilerModule.OnBuildStarted().AddRaw(this, &FSolarisEditorModule::OnScriptBuildStarted);
	SolarisEditor->OnBuildDiagnosticHandle = CompilerModule.OnBuildDiagnostic().AddRaw(this, &FSolarisEditorModule::OnScriptDiagnostic);
	SolarisEditor->OnBuildAssetsDigestDiagnosticHandle = CompilerModule.OnBuildAssetsDigestDiagnostic().AddRaw(this, &FSolarisEditorModule::OnAssetsDigestDiagnostic);
	SolarisEditor->OnBuildCompleteHandle = CompilerModule.OnBuildComplete().AddRaw(this, &FSolarisEditorModule::OnScriptBuildComplete);
	SolarisEditor->OnBuildAssetsDigestCompleteHandle = CompilerModule.OnBuildAssetDigestComplete().AddRaw(this, &FSolarisEditorModule::OnAssetDigestBuildComplete);

	SolarisEditor->ForceLinkDelegate = SolBuildNotifications::FForceLinkDelegate::CreateRaw(this, &FSolarisEditorModule::OnForceLink);

	FCoreDelegates::OnAllModuleLoadingPhasesComplete.AddRaw(this, &FSolarisEditorModule::OnAllModuleLoadingPhasesComplete);
	FPackageName::OnContentPathMounted().AddRaw(this, &FSolarisEditorModule::OnContentPathMounted);
	FPackageName::OnContentPathDismounted().AddRaw(this, &FSolarisEditorModule::OnContentPathDismounted);

	FGlobalTabmanager::Get()->RegisterNomadTabSpawner(IVersaTilesIde::VisualVerseTabName, FOnSpawnTab::CreateRaw(this, &FSolarisEditorModule::OpenVisualVerseTabCallback)).SetAutoGenerateMenuEntry(false);

	static const FName LevelEditorModuleName("LevelEditor");
	if (FModuleManager::Get().IsModuleLoaded(LevelEditorModuleName))
	{
		FLevelEditorModule& LevelEditorModule = FModuleManager::GetModuleChecked<FLevelEditorModule>(LevelEditorModuleName);
#if PLATFORM_WINDOWS
		LevelEditorCreatedHandle = LevelEditorModule.OnLevelEditorCreated().AddLambda([this, &LevelEditorModule](TSharedPtr<ILevelEditor> LevelEditor)
			{
				if (TSharedPtr<FTabManager> LevelEditorTabManager = LevelEditorModule.GetLevelEditorTabManager())
				{
					// Legacy VerseExplorer is force-closed at map open to mitigate performance issues; users reopen manually.
					if (!bUseVerseExplorer2)
					{
						if (TSharedPtr<SDockTab> ExistingVerseExplorerTab = LevelEditorTabManager->FindExistingLiveTab(FTabId(IVersaTilesIde::VerseExplorerTabName)))
						{
							ExistingVerseExplorerTab->RequestCloseTab();
						}
					}
				}
			});

		LevelEditorTabManagerChangedHandle = LevelEditorModule.OnTabManagerChanged().AddLambda([this, &LevelEditorModule]()
			{
				TSharedPtr<FTabManager> LevelEditorTabManager = LevelEditorModule.GetLevelEditorTabManager();
				if (ensureMsgf(LevelEditorTabManager.IsValid(), TEXT("This callback should have guaranteed that the TabManager was just changed and thus should be availible.")))
				{
					LevelEditorTabManager->RegisterTabSpawner(IVersaTilesIde::VerseExplorerTabName, FOnSpawnTab::CreateRaw(this, &FSolarisEditorModule::OpenVerseExplorerTabCallback))
						.SetAutoGenerateMenuEntry(false)
						.SetDisplayName(LOCTEXT("VerseExplorerTabName", "Verse Explorer"))
						.SetIcon(FSlateIcon(FSolarisEditorStyle::Get().GetStyleSetName(), FSolarisEditorStyle::VerseExplorer));
				}
			});
#endif

		LevelEditorLayoutExtensionHandle = LevelEditorModule.OnRegisterLayoutExtensions().AddLambda([](FLayoutExtender& Extender)
			{
				Extender.ExtendLayout(
					LevelEditorTabIds::LevelEditorSceneOutliner,
					ELayoutExtensionPosition::After,
					FTabManager::FTab(IVersaTilesIde::VerseExplorerTabName,
						ETabState::OpenedTab));
			});
	}

	// if the CVar is set in the config, then propagate it to the settings object
	if (CVarUseInsidersVSCodeIfAvailable->TestFlags(EConsoleVariableFlags::ECVF_CreatedFromIni))
	{
		UVerseEditorSettings::SetUseInsidersVSCodeIfAvailable(CVarUseInsidersVSCodeIfAvailable->GetBool());
	}

	UseInsidersVSCodeCVarDelegateHandle = CVarUseInsidersVSCodeIfAvailable->OnChangedDelegate().AddLambda([](IConsoleVariable* CVar)
		{
			UVerseEditorSettings::SetUseInsidersVSCodeIfAvailable(CVar->GetBool());
		});

	SolarisEditor->InitToolMenuData();

	FPropertyEditorModule& PropertyModule = FModuleManager::GetModuleChecked<FPropertyEditorModule>("PropertyEditor");

	PropertyModule.RegisterCustomPropertyTypeLayout(FName("UI_vector2"), FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FMathStructCustomization::MakeInstance));
	PropertyModule.RegisterCustomPropertyTypeLayout(FName("UI_vector2i"), FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FMathStructCustomization::MakeInstance));
	PropertyModule.RegisterCustomPropertyTypeLayout(FName("SpatialMath_rotation"), FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FVerseRotationStructProxyCustomization::MakeInstance));
	PropertyModule.RegisterCustomPropertyTypeLayout(FName("VerseRotation_Deprecated"), FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FVerseRotationStructProxyCustomization::MakeInstance));
	PropertyModule.RegisterCustomPropertyTypeLayout(FName("VerseStringProperty"), FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FVerseStringCustomization::MakeInstance));

	PropertyModule.RegisterCustomPropertyTypeLayout(NAME_Vector, FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FSpatialVectorCustomization::MakeInstance<FVector>), MakeShared<FSpatialVectorPropertyTypeIdentifier>());
	PropertyModule.RegisterCustomPropertyTypeLayout(NAME_Vector3d, FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FSpatialVectorCustomization::MakeInstance<FVector3d>), MakeShared<FSpatialVectorPropertyTypeIdentifier>());

	PropertyModule.RegisterCustomClassLayout(FName("VerseEditorSettings"), FOnGetDetailCustomizationInstance::CreateStatic(&FVerseEditorSettingsDetails::MakeInstance));

	PropertyModule.NotifyCustomizationModuleChanged();

	VerseClassActions = MakeShared<FAssetTypeActions_VerseClass>();

	FAssetToolsModule& AssetToolsModule = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
	AssetToolsModule.Get().RegisterAssetTypeActions(VerseClassActions.ToSharedRef());
	AssetToolsModule.Get().RegisterIsNameAllowedDelegate("SolarisEditorModule", FIsNameAllowed::CreateRaw(this, &FSolarisEditorModule::IsValidAssetName));
	AssetToolsModule.Get().RegisterSanitizeNameDelegate("SolarisEditorModule", FSanitizeName::CreateRaw(this, &FSolarisEditorModule::SanitizeName));

	// Initialize the alias manager that is responsible to display in the content browser the verse assets by their category
	if (FSlateApplication::IsInitialized() && !IsRunningCommandlet())
	{
		VerseAliasManager = MakeUnique<FVerseClassAliasManager>();
	}

	// Bind calls to the VerseWorkflowServerModule
	IVerseWorkflowServerModule& VerseWorkflowServerModule = IVerseWorkflowServerModule::Get();
	VerseWorkflowServerModule.SetVerseExtensionVsixInfo(GetVerseExtensionVsixInfo());
	VerseWorkflowServerModule.OnBuildScripts().BindRaw(this, &FSolarisEditorModule::BuildScripts, ISolarisEditorModule::EBuildScriptsInstigator::User);
	VerseWorkflowServerModule.CanBuildScripts().BindLambda([this]() -> bool
	{
		return SolarisEditor.IsValid()
		&& SolarisEditor->CanBuildScripts()
		&& !GIsSlowTask
		&& FSlateApplication::IsInitialized() && !FSlateApplication::Get().GetActiveModalWindow().IsValid();
	});
	
	VerseWorkflowClientConnected = VerseWorkflowServerModule.OnClientConnected().AddLambda([this](const VerseMessageServer::EClientId ClientId) {
		IVerseWorkflowServerModule& VerseWorkflowServerModule = IVerseWorkflowServerModule::Get();

		if(CVarCheckVSCodePrerequisites->GetBool())
		{
			// A connected client implies VS Code is installed AND the Verse extension is loaded so we
			// can set this to false as the extension will handle updating itself if needed.
			// (AsyncTask -> CVar mutations are only allowed on the game thread and this is the workflow server's thread)
			AsyncTask(ENamedThreads::GameThread, []()
			{
				CVarCheckVSCodePrerequisites->Set(false);
			});
		}

		if (SolarisEditor->CurrentBuildScriptsIcon == &SolarisEditor->BuildScriptsSuccessIcon)
		{
			VerseWorkflowServerModule.UpdateBuildState(VerseWorkflowProtocol::EBuildState::Success);
		}
		else if (SolarisEditor->CurrentBuildScriptsIcon == &SolarisEditor->BuildScriptsWarningIcon)
		{
			VerseWorkflowServerModule.UpdateBuildState(VerseWorkflowProtocol::EBuildState::Warnings);
		}
		else if (SolarisEditor->CurrentBuildScriptsIcon == &SolarisEditor->BuildScriptsErrorIcon)
		{
			VerseWorkflowServerModule.UpdateBuildState(VerseWorkflowProtocol::EBuildState::Errors);
		}
		else
		{
			VerseWorkflowServerModule.UpdateBuildState(VerseWorkflowProtocol::EBuildState::NoBuild);
		}
	});

#if !UE_BUILD_SHIPPING
	// Callback invoked when dynamic instancing for Verse class types is toggled on/off via the console.
	Verse::CVarUseDynamicSubobjectInstancing.AsVariable()->OnChangedDelegate().AddLambda([](IConsoleVariable* CVar)
	{
		const bool bUseDynamicSubobjectInstancing = CVar->GetBool();

		TArray<UClass*> DerivedNonVerseClasses;

		// Conform existing Verse classes to match the new setting.
		for (TObjectIterator<UVerseClass> ClassIt; ClassIt; ++ClassIt)
		{
			UVerseClass* VerseClass = *ClassIt;
			if (VerseClass->HasAllClassFlags(CLASS_NewerVersionExists))
			{
				continue;
			}

			if (bUseDynamicSubobjectInstancing)
			{
				VerseClass->EnableDynamicInstancedReferenceSupport();
			}
			else
			{
				VerseClass->DisableDynamicInstancedReferenceSupport();
			}

			// Gather derived non-Verse types (e.g. prefabs).
			TArray<UClass*> DerivedClasses;
			GetDerivedClasses(VerseClass, DerivedClasses);
			for (UClass* DerivedClass : DerivedClasses)
			{
				if (!DerivedClass->GetClass()->IsChildOf<UVerseClass>()
					&& DerivedClass->GetClass()->HasAnyClassFlags(CLASS_CompiledFromBlueprint))
				{
					DerivedNonVerseClasses.AddUnique(DerivedClass);
				}
			}
		}

		// Sort in order from parent to child non-Verse classes. This is only needed here if
		// the CVar reset the Verse class traits and we need to propagate that down through
		// all classes that inherit it from them in hierarchical order. This is otherwise
		// not a user-facing trait, so e.g. recompiling a prefab won't change this state.
		Algo::TopologicalSort(DerivedNonVerseClasses, [](UClass* DerivedNonVerseClass)
		{
			TArray<UClass*> Dependencies;
			UClass* SuperClass = DerivedNonVerseClass->GetSuperClass();
			while (!SuperClass->GetClass()->IsChildOf<UVerseClass>())
			{
				Dependencies.Add(SuperClass);
				SuperClass = SuperClass->GetSuperClass();
			}

			return Dependencies;
		});

		// Re-link non-Verse types to reset the inherited dynamic instancing trait.
		for (UClass* DerivedNonVerseClass : DerivedNonVerseClasses)
		{
			DerivedNonVerseClass->StaticLink();
		}
	});
#endif	// !UE_BUILD_SHIPPING

	UE::UnrealEd::PackageTools_Private::OnUnloadPackagesDelegate.AddRaw(this, &FSolarisEditorModule::OnUnloadPackages);
}

bool FSolarisEditorModule::IsValidAssetName(const FString& Name, FText* OutErrorMessage)
{
	const FText VerseIdentifierTerm = LOCTEXT("VerseIdentifierTerm", "Name");
	return UE::Core::FVersePath::IsValidIdent(*Name, OutErrorMessage, &VerseIdentifierTerm);
}

void FSolarisEditorModule::SanitizeName(FString& NameToSanitize)
{
	static const TCHAR* Fallback = TEXT("Asset");
	NameToSanitize = UE::Core::MakeValidVerseIdentifier(NameToSanitize, Fallback);

	// A legal identifier that can't name an asset counts as nothing usable left: a reserved filename (e.g. "CON", made
	// from "C-ON"), or a name an FName reads as None ("None", or e.g. "_123", made from "123", whose trailing "_<digits>"
	// FName reads as its number, leaving an empty name).
	FText Unused;
	if (!FFileHelper::IsFilenameValidForSaving(NameToSanitize, Unused))
	{
		NameToSanitize = Fallback;
	}
}

TSharedRef<SDockTab> FSolarisEditorModule::OpenVisualVerseTabCallback(const FSpawnTabArgs& SpawnTabArgs)
{
	bool bStat = false;
	TSharedRef<SDockTab> Tab = this->OpenVisualVerseTab(SpawnTabArgs.GetOwnerWindow(), bStat, uLang::EVersaTilesIdeLayout::AllEnabled);
	ensureAlways(bStat);
	return Tab;
}

TSharedRef<SDockTab> FSolarisEditorModule::OpenVerseExplorerTabCallback(const FSpawnTabArgs& SpawnTabArgs)
{
	bool bStat = false;
	TSharedRef<SDockTab> Tab = this->OpenVisualVerseTab(SpawnTabArgs.GetOwnerWindow(), bStat, uLang::EVersaTilesIdeLayout::VerseExplorerOnly);
	ensureAlways(bStat);
	return Tab;
}

void FSolarisEditorModule::OnUnloadPackages(const TSet<UPackage*> PackagesToUnload)
{
	using namespace ::Verse::Names;

	// TODO: (yiliang.siew)
	// In the future, we should also respond to FCoreDelegates::CleanupUnloadingObjects as well to patch any references
	// to those UObjects in existing `UVerseClass`es.  and then release the packages that correspond to those objects.
	if (PackagesToUnload.Num() == 0 || !ISolarisLoadCompilerModule::IsLoaded())
	{
		return;
	}

	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	TSharedPtr<ISolarisRuntime> Runtime = CompilerModule.GetWorkingRuntime();
	if (!Runtime)
	{
		return;
	}
	// Packages unloaded together can refer to each other, so they are released together
	TArray<FName> VersePackageNames;
	for (const UPackage* PackageToUnload : PackagesToUnload)
	{
		if (const FName VersePackageName = Verse::FPackageName::GetVersePackageNameFromUPackagePath(PackageToUnload->GetFName()); VersePackageName != NAME_None)
		{
			VersePackageNames.Add(VersePackageName);
			VersePackageNames.Emplace(GetVersePackageNameForAssets(FStringView(PackageToUnload->GetName())));
		}
	}
	Runtime->ReleasePackage(VersePackageNames);
}

void FSolarisEditorModule::ShutdownModule()
{
	if (ISolarisLoadCompilerModule::IsLoaded())
	{
		ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
		CompilerModule.OnBuildComplete().Remove(SolarisEditor->OnBuildCompleteHandle);
		CompilerModule.OnBuildDiagnostic().Remove(SolarisEditor->OnBuildDiagnosticHandle);
		CompilerModule.OnBuildAssetsDigestDiagnostic().Remove(SolarisEditor->OnBuildAssetsDigestDiagnosticHandle);
		CompilerModule.OnBuildStarted().Remove(SolarisEditor->OnBuildStartedHandle);
		CompilerModule.OnBuildAssetDigestComplete().Remove(SolarisEditor->OnBuildAssetsDigestCompleteHandle);
	}

	if (FModuleManager::Get().IsModuleLoaded("PropertyEditor"))
	{
		FPropertyEditorModule& PropertyModule = FModuleManager::GetModuleChecked<FPropertyEditorModule>("PropertyEditor");
		PropertyModule.UnregisterCustomPropertyTypeLayout(FName("VerseRotation"));
		PropertyModule.UnregisterCustomPropertyTypeLayout(FName("SpatialMath_vector3"));
		PropertyModule.UnregisterCustomPropertyTypeLayout(FName("VerseStringProperty"));
		PropertyModule.UnregisterCustomClassLayout(FName("VerseEditorSettings"));

		PropertyModule.NotifyCustomizationModuleChanged();
	}
	IModularFeatures::Get().UnregisterModularFeature(UE::PIE::IOutOfDateAssetCompilation::GetModularFeatureName(), static_cast<UE::PIE::IOutOfDateAssetCompilation*>(this));
	IModularFeatures::Get().UnregisterModularFeature(IPIEAuthorizer::GetModularFeatureName(), static_cast<IPIEAuthorizer*>(this));
	IModularFeatures::Get().UnregisterModularFeature(IVerseEditorAccessor::GetModularFeatureName(), VSCodeVerseEditorAccessor.Get());
	IModularFeatures::Get().UnregisterModularFeature(IVerseEditorAccessor::GetModularFeatureName(), CustomCommandLineVerseEditorAccessor.Get());
	VSCodeVerseEditorAccessor.Reset();
	CustomCommandLineVerseEditorAccessor.Reset();

	if (ISourceControlWindowsModule* SourceControlWindowsModule = ISourceControlWindowsModule::TryGet())
	{
		SourceControlWindowsModule->OnChangelistFileDoubleClicked().Remove(ChangelistFileDoubleClickedHandle);
	}

	if (FModuleManager::Get().IsModuleLoaded("AssetTools"))
	{
		FAssetToolsModule& AssetToolsModule = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
		if (VerseClassActions)
		{
			AssetToolsModule.Get().UnregisterAssetTypeActions(VerseClassActions.ToSharedRef());
			VerseClassActions.Reset();
		}
		AssetToolsModule.Get().UnregisterIsNameAllowedDelegate("SolarisEditorModule");
		AssetToolsModule.Get().UnregisterSanitizeNameDelegate("SolarisEditorModule");
	}

	if (FModuleManager::Get().IsModuleLoaded("LevelEditor"))
	{
		FLevelEditorModule& LevelEditorModule = FModuleManager::GetModuleChecked<FLevelEditorModule>("LevelEditor");
		LevelEditorModule.OnLevelEditorCreated().Remove(LevelEditorCreatedHandle);
		LevelEditorModule.OnTabManagerChanged().Remove(LevelEditorTabManagerChangedHandle);
		LevelEditorModule.OnRegisterLayoutExtensions().Remove(LevelEditorLayoutExtensionHandle);
	}

	if (IVerseWorkflowServerModule::IsLoaded())
	{
		IVerseWorkflowServerModule& VerseWorkflowServerModule = IVerseWorkflowServerModule::Get();
		VerseWorkflowServerModule.OnBuildScripts().Unbind();
		VerseWorkflowServerModule.CanBuildScripts().Unbind();
		VerseWorkflowServerModule.OnClientConnected().Remove(VerseWorkflowClientConnected);
	}

	// Remove the Content Browser integration
	SolarisEditor->VerseFileDataSource.Reset();

	FCoreDelegates::GetOnPostEngineInit().RemoveAll(this);
	FPackageName::OnContentPathMounted().RemoveAll(this);
	FPackageName::OnContentPathDismounted().RemoveAll(this);
	
	FGlobalTabmanager::Get()->UnregisterNomadTabSpawner(IVersaTilesIde::VisualVerseTabName);

	// Clear a delegate that may still be registered
	UToolMenus::UnRegisterStartupCallback(this);

	// Remove all entries we added
	UToolMenus::UnregisterOwner(this);

	// Remove all Verse objects aliases	
	VerseAliasManager.Reset();

	if (UseInsidersVSCodeCVarDelegateHandle.IsValid())
	{
		CVarUseInsidersVSCodeIfAvailable->OnChangedDelegate().Remove(UseInsidersVSCodeCVarDelegateHandle);
		UseInsidersVSCodeCVarDelegateHandle.Reset();
	}
	FPackageName::OnContentPathDismounted().RemoveAll(this);

	UE::UnrealEd::PackageTools_Private::OnUnloadPackagesDelegate.RemoveAll(this);
}

void FSolarisEditorModule::SetCurrentProject(const FVerseEditorProjectInfo& ProjectInfo)
{
	ISolarisLoadCompilerModule::Get().SetCurrentProject(ProjectInfo.Name);

	if (ensureAlways(SolarisEditor))
	{
		if (!SolarisEditor->CurrentProjectInfo.Name.Equals(ProjectInfo.Name))
		{
			SolarisEditor->CurrentProjectInfo = {.Name = ProjectInfo.Name};
		}
		if (!SolarisEditor->CurrentProjectInfo.VersePath.Equals(ProjectInfo.VersePath, ESearchCase::CaseSensitive))
		{
			SolarisEditor->CurrentProjectInfo.VersePath = ProjectInfo.VersePath;
			bGeneratedProjectFilesStale = true;
		}
		SolarisEditor->ResetBuildScriptsIcon();
	}

	if (ProjectInfo != CurrentProject)
	{
		CurrentProject = ProjectInfo;
		// Broadcast a copy: a listener that calls SetCurrentProject again would otherwise change it under later listeners
		const FVerseEditorProjectInfo ChangedProject = CurrentProject;
		OnCurrentProjectChangedEvent.Broadcast(ChangedProject);
	}
}

void FSolarisEditorModule::UpdateVerseIde(const FString& ProjectName, TArray<uLang::CUTF8String> ProjectContentDirs)
{
	if (ensureAlways(SolarisEditor))
	{
		if (!SolarisEditor->CurrentProjectInfo.Name.Equals(ProjectName))
		{
			SolarisEditor->CurrentProjectInfo = {.Name = ProjectName};
		}
		SolarisEditor->ProjectContentDirs = MoveTemp(ProjectContentDirs);
		if (SolarisEditor->ProjectContentDirs.IsEmpty())
		{
			SolarisEditor->CachedWorkspaceFolders.Empty();
		}
		SolarisEditor->UpdateVersaTilesIde();

		// TODO: Fix ValkyrieProjectManager so it emits 'UpdateVerseIde' before the final verse-build when opening a project.
		//	ie, perhaps batch compiles till after all projects have loaded and then call 'UpdateVerseIde' pre batch-build?
		//	ATM we are re-generating project files here as during project open we are calling 'UpdateVerseIde' AFTER all
		//	Verse builds have completed which means they did not include 'ProjectContentDirs' when serializing out their source
		SolarisEditor->GenerateProjectFiles();
	}
}

void FSolarisEditorModule::SetValidPermissionRoles(TSet<FString> PermissionRoles)
{
	if (ensure(SolarisEditor))
	{
		SolarisEditor->CurrentPermissionRoles = PermissionRoles;
	}
}

TSet<FString> FSolarisEditorModule::GetValidPermissionRoles() const
{
	if (ensure(SolarisEditor))
	{
		return SolarisEditor->CurrentPermissionRoles;
	}
	else
	{
		return {};
	}
}

void FSolarisEditorModule::SetHasEpicDeveloperPermission(const bool bHasPermission)
{
	if (ensure(SolarisEditor))
	{
		SolarisEditor->bHasEpicDeveloperPermission = bHasPermission;
	}
}

bool FSolarisEditorModule::GetHasEpicDeveloperPermission() const
{
	if (ensure(SolarisEditor))
	{
		return SolarisEditor->bHasEpicDeveloperPermission;
	}
	else
	{
		return false;
	}
}

void FSolarisEditorModule::SetVKRestrictiveModeEnabled(const bool bEnabled)
{
	if (ensure(SolarisEditor))
	{
		SolarisEditor->bVKRestrictiveModeEnabled = bEnabled;
	}

	// Drive content browser integration based on whether we are in restrictive mode or not
	// SetContentBrowserIntegrationEnabled(!bEnabled);
}

bool FSolarisEditorModule::GetVKRestrictiveModeEnabled() const
{
	if (ensure(SolarisEditor))
	{
		return SolarisEditor->bVKRestrictiveModeEnabled;
	}
	else
	{
		return true;
	}
}

void FSolarisEditorModule::SetContentBrowserIntegrationEnabled(bool bEnable)
{
	if (bEnable)
	{
		InitializeContentBrowserIntegration();

		if (UContentBrowserDataSubsystem* ContentBrowserDataSubsystem = IContentBrowserDataModule::Get().GetSubsystem())
		{
			ContentBrowserDataSubsystem->ActivateDataSource("VerseData");
		}
		
	}
	else
	{
		ShutdownContentBrowserIntegration();

		if (UContentBrowserDataSubsystem* ContentBrowserDataSubsystem = IContentBrowserDataModule::Get().GetSubsystem())
		{
			ContentBrowserDataSubsystem->DeactivateDataSource("VerseData");
		}
	}
}

bool FSolarisEditorModule::OpenCurrentVSCodeWorkspace() const
{
	// Make sure we have a current project before we launch VSCode
	if (bGeneratedProjectFilesStale
		|| !FPaths::FileExists(FULangConversionUtils::ULangStrToFString(GetProjectFilePath()))
		|| !FPaths::FileExists(SolarisEditor->VSCodeWorkspaceFilePath))
	{
		SolarisEditor->GenerateProjectFiles();
		bGeneratedProjectFilesStale = false;
	}

	// Try launching VSCode and nav to the specified workspace and line
	FString Arguments = FString(TEXT("--disable-workspace-trust"));
	if (SolarisEditor->VSCodeWorkspaceFilePath.Len() > 0)
	{
		Arguments.InsertAt(0, FString::Printf(TEXT("\"%s\" "), *SolarisEditor->VSCodeWorkspaceFilePath));
	} 
	else
	{
		return false;
	}

	return OpenVSCodeWithArguments({ Arguments });
}

bool FSolarisEditorModule::EditVerseFile(const FString& InFilePath, const int32 InLine, const int32 InCharacter) const
{
	LastVerseFileOpenResult = FVerseEditorOpenResult();
	LastVerseFileOpenResult.FilePath = InFilePath;
	LastVerseFileOpenResult.Line = InLine;
	LastVerseFileOpenResult.Column = InCharacter;

	if (!USolEditorSanitizationSettings::IsPathValid(InFilePath))
	{
		UE_LOGF(LogSolarisEditor, Log, "Failed to open verse file: path '%ls' did not pass sanitization check.", *InFilePath);
		return false;
	}

	if (!FPaths::FileExists(InFilePath))
	{
		UE_LOGF(LogSolarisEditor, Log, "Failed to open verse file: path '%ls' does not exist.", *InFilePath);
		return false;
	}

	// The user's chosen editor (Editor Preferences > Content Editors > Verse), else the default.
	IVerseEditorAccessor* Accessor = GetActiveVerseEditorAccessor();
	if (Accessor && Accessor->OpenFileAtLine(InFilePath, InLine, InCharacter))
	{
		LastVerseFileOpenResult.EditorId = Accessor->GetFName();
		LastVerseFileOpenResult.bSucceeded = true;
		return true;
	}

	// Same chain as before editors were selectable: a failed editor falls back to VS Code, then to the OS.
	if (Accessor != VSCodeVerseEditorAccessor.Get() && VSCodeVerseEditorAccessor)
	{
		UE_LOGF(LogSolarisEditor, Warning, "Verse editor '%ls' could not open '%ls'; trying Visual Studio Code.",
			Accessor ? *Accessor->GetFName().ToString() : TEXT("<none>"), *InFilePath);
		if (VSCodeVerseEditorAccessor->OpenFileAtLine(InFilePath, InLine, InCharacter))
		{
			LastVerseFileOpenResult.EditorId = VSCodeVerseEditorAccessor->GetFName();
			LastVerseFileOpenResult.bSucceeded = true;
			return true;
		}
	}

	FString PlatformFilePath = InFilePath;
	FPaths::MakePlatformFilename(PlatformFilePath);
	if (FPlatformProcess::LaunchFileInDefaultExternalApplication(*PlatformFilePath))
	{
		LastVerseFileOpenResult.bSucceeded = true;
		LastVerseFileOpenResult.bUsedOsFallback = true;
		return true;
	}

	return false;
}

bool FSolarisEditorModule::OpenVerseFileInVSCode(const FString& InFilePath, const int32 InLine, const int32 InCharacter) const
{
	// Make sure we have a current project before we launch VSCode
	if (bGeneratedProjectFilesStale
		|| !FPaths::FileExists(FULangConversionUtils::ULangStrToFString(GetProjectFilePath()))
		|| !FPaths::FileExists(SolarisEditor->VSCodeWorkspaceFilePath))
	{
		SolarisEditor->GenerateProjectFiles();
		bGeneratedProjectFilesStale = false;
	}

	FString PlatformFilePath = InFilePath;
	FPaths::MakePlatformFilename(PlatformFilePath);

	// Try launching VSCode and nav to the specified workspace and line
	FString Arguments = FString::Printf(TEXT("--disable-workspace-trust -g \"%s\""), *PlatformFilePath);
	if (InLine > 0)
	{
		Arguments.Append(FString::Printf(TEXT(":%d:%d"), InLine, InCharacter));
	}
	if (SolarisEditor->VSCodeWorkspaceFilePath.Len() > 0)
	{
		Arguments.InsertAt(0, FString::Printf(TEXT("\"%s\" "), *SolarisEditor->VSCodeWorkspaceFilePath));
	}

	return OpenVSCodeWithArguments({ Arguments });
}

TArray<IVerseEditorAccessor*> FSolarisEditorModule::GetVerseEditorAccessors() const
{
	return IModularFeatures::Get().GetModularFeatureImplementations<IVerseEditorAccessor>(IVerseEditorAccessor::GetModularFeatureName());
}

IVerseEditorAccessor* FSolarisEditorModule::FindVerseEditorAccessor(const FName EditorId) const
{
	for (IVerseEditorAccessor* Accessor : GetVerseEditorAccessors())
	{
		if (Accessor->GetFName() == EditorId)
		{
			return Accessor;
		}
	}
	return nullptr;
}

IVerseEditorAccessor* FSolarisEditorModule::GetDefaultVerseEditorAccessor() const
{
	if (IVerseEditorAccessor* Accessor = FindVerseEditorAccessor(GetDefaultVerseEditorId()))
	{
		return Accessor;
	}
	return VSCodeVerseEditorAccessor.Get();
}

IVerseEditorAccessor* FSolarisEditorModule::GetActiveVerseEditorAccessor() const
{
	// Looked up on every call rather than cached, so it does not matter when (or whether) the plugin that
	// provides the preferred editor loads.
	const FName Preferred = UVerseEditorSettings::GetPreferredVerseEditor();
	if (Preferred.IsNone())
	{
		return GetDefaultVerseEditorAccessor();
	}

	IVerseEditorAccessor* Accessor = FindVerseEditorAccessor(Preferred);
	if (Accessor && Accessor->IsAvailable())
	{
		return Accessor;
	}

	if (!bWarnedMissingPreferredVerseEditor)
	{
		bWarnedMissingPreferredVerseEditor = true;
		UE_LOGF(LogSolarisEditor, Warning, "Preferred Verse editor '%ls' is %ls; using the default Verse editor instead.",
			*Preferred.ToString(), Accessor ? TEXT("unavailable") : TEXT("not registered (is the plugin that provides it enabled?)"));
	}
	return GetDefaultVerseEditorAccessor();
}

bool FSolarisEditorModule::SetPreferredVerseEditor(const FName EditorId)
{
	if (!EditorId.IsNone() && !FindVerseEditorAccessor(EditorId))
	{
		UE_LOGF(LogSolarisEditor, Error, "Cannot select Verse editor '%ls': no Verse editor with that name is registered.", *EditorId.ToString());
		return false;
	}

	UVerseEditorSettings::SetPreferredVerseEditor(EditorId);
	bWarnedMissingPreferredVerseEditor = false;
	return true;
}

bool FSolarisEditorModule::DiffVerseFilesInVSCode(const FString& InFilePathA, const FString& InFilePathB) const
{
	TArray<FString> InputFiles = { InFilePathA, InFilePathB };

	for (const FString& InputFile : InputFiles)
	{
		if (!USolEditorSanitizationSettings::IsPathValid(InputFile))
		{
			UE_LOGF(LogSolarisEditor, Log, "File path '%ls' did not pass sanitization check.", *InputFile);
			return false;
		}
		if (!FPaths::FileExists(InputFile))
		{
			UE_LOGF(LogSolarisEditor, Log, "File path '%ls' did not exist.", *InputFile);
			return false;
		}
	}

	// Make sure we have a current project before we launch VSCode
	if (bGeneratedProjectFilesStale
		|| !FPaths::FileExists(FULangConversionUtils::ULangStrToFString(GetProjectFilePath()))
		|| !FPaths::FileExists(SolarisEditor->VSCodeWorkspaceFilePath))
	{
		SolarisEditor->GenerateProjectFiles();
		bGeneratedProjectFilesStale = false;
	}

	FString PlatformFilePathA = InFilePathA;
	FString PlatformFilePathB = InFilePathB;
	FPaths::MakePlatformFilename(PlatformFilePathA);
	FPaths::MakePlatformFilename(PlatformFilePathB);

	// Try launching VSCode and nav to the specified workspace and line
	FString Arguments = FString::Printf(TEXT("--disable-workspace-trust --diff \"%s\" \"%s\""), *PlatformFilePathA, *PlatformFilePathB);
	if (SolarisEditor->VSCodeWorkspaceFilePath.Len() > 0)
	{
		Arguments.InsertAt(0, FString::Printf(TEXT("\"%s\" "), *SolarisEditor->VSCodeWorkspaceFilePath));
	}

	if (OpenVSCodeWithArguments({ Arguments }))
	{
		return true;
	}

	return false;
}

bool FSolarisEditorModule::MergeVerseFileInVSCode(const FString& InFilePath, const FString& InBasePath, const FString& InMinePath, const FString& InTheirsPath) const
{
	TArray<FString> InputFiles = { InFilePath, InBasePath, InMinePath, InTheirsPath };

	for (const FString& InputFile : InputFiles)
	{
		if (!USolEditorSanitizationSettings::IsPathValid(InputFile))
		{
			UE_LOGF(LogSolarisEditor, Log, "File path '%ls' did not pass sanitization check.", *InputFile);
			return false;
		}
		if (!FPaths::FileExists(InputFile))
		{
			UE_LOGF(LogSolarisEditor, Log, "File path '%ls' did not exist.", *InputFile);
			return false;
		}
	}

	// Make sure we have a current project before we launch VSCode
	if (bGeneratedProjectFilesStale
		|| !FPaths::FileExists(FULangConversionUtils::ULangStrToFString(GetProjectFilePath()))
		|| !FPaths::FileExists(SolarisEditor->VSCodeWorkspaceFilePath))
	{
		SolarisEditor->GenerateProjectFiles();
		bGeneratedProjectFilesStale = false;
	}

	FString PlatformFilePath = InFilePath;
	FString PlatformBasePath = InBasePath;
	FString PlatformMinePath = InMinePath;
	FString PlatformTheirsPath = InTheirsPath;
	FPaths::MakePlatformFilename(PlatformFilePath);
	FPaths::MakePlatformFilename(PlatformBasePath);
	FPaths::MakePlatformFilename(PlatformMinePath);
	FPaths::MakePlatformFilename(PlatformTheirsPath);

	// Try launching VSCode and nav to the specified workspace and line
	FString Arguments = FString::Printf(TEXT("--disable-workspace-trust --merge \"%s\" \"%s\" \"%s\" \"%s\""), *PlatformTheirsPath, *PlatformMinePath, *PlatformBasePath, *PlatformFilePath);
	if (SolarisEditor->VSCodeWorkspaceFilePath.Len() > 0)
	{
		Arguments.InsertAt(0, FString::Printf(TEXT("\"%s\" "), *SolarisEditor->VSCodeWorkspaceFilePath));
	}

	if (OpenVSCodeWithArguments({ Arguments }))
	{
		return true;
	}

	return false;
}

bool FSolarisEditorModule::OpenVSCodeWithArguments(const TArray<FString> InArguments) const
{
	FString Arguments; 
	for (FString Arg : InArguments)
	{
		Arguments.Append(Arg);
		Arguments.Append(" ");
	}

	FString VSCodeInstalledPath;
	CheckVSCodePrerequisitesAndPrompt(VSCodeInstalledPath);
	// Try to launch the installed VSCode or VPL, static for easy debugging
	// TODO: (yiliang.siew) We are disabling this in 21.20 for now since we are not shipping Visual Verse then.
	// This needs to be split out to launch either Visual Verse or VS Code with the appropriate workspace rather than
	// this multi-level fallback.
	static constexpr bool bLaunchVersaTile = false;
	FString VerseEditorExePath = bLaunchVersaTile ? GetVPLExecutablePath() : GetVSCodeExecutablePath();
	if (!VerseEditorExePath.IsEmpty())
	{
#if PLATFORM_WINDOWS
		FProcHandle ProcHandle = FPlatformProcess::CreateProc(*VerseEditorExePath, *Arguments, true, true, true, nullptr, 0, nullptr, nullptr, nullptr);
		if (ProcHandle.IsValid())
		{
			FPlatformProcess::CloseProc(ProcHandle);
		}
		else
		{
			return false;
		}
#else
		FPlatformProcess::LaunchFileInDefaultExternalApplication(*VerseEditorExePath, *Arguments, ELaunchVerb::Open, false);
#endif
		return true;
	}

	// If that failed, try just the command "code" and hope it's in the path
	if (FPlatformProcess::LaunchFileInDefaultExternalApplication(TEXT("code"), *Arguments, ELaunchVerb::Open, false))
	{
		return true;
	}

	return false;
}

TSharedRef<SVerseExplorer> FSolarisEditorModule::CreateVerseExplorer()
{
	FSolarisEditor* SolarisEditorRef = SolarisEditor.Get();

	TSharedRef<SVerseExplorer> Explorer = SNew(SVerseExplorer)
		.OnVerseFilesChanged_Lambda([SolarisEditorRef]()
		{
			if (SolarisEditorRef && bVerseExplorerRebuildOnAction && SolarisEditorRef->CanBuildScripts())
			{
				SolarisEditorRef->BuildScripts();
			}
		})
		.OnRebuildRequested_Lambda([SolarisEditorRef]()
		{
			if (SolarisEditorRef)
			{
				SolarisEditorRef->BuildScripts(ISolarisEditorModule::EBuildScriptsInstigator::User);
			}
		})
		.OnNewTemplateRequested_Lambda([SolarisEditorRef](const FString& Directory, FString& OutFilePath)
		{
			if (SolarisEditorRef)
			{
				FString FileName;
				FString FileContents;
				SolarisEditorRef->PromptWithVerseTemplates(FileName, FileContents);
				if (!FileName.IsEmpty())
				{
					OutFilePath = Directory / FileName + TEXT(".verse");
					if (FPaths::FileExists(OutFilePath))
					{
						FMessageDialog::Open(EAppMsgType::Ok,
							FText::Format(LOCTEXT("FileExistsErrorBody", "Could not write to {0}"), FText::FromString(OutFilePath)),
							LOCTEXT("FileExistsErrorHeader", "File already exists!"));
						OutFilePath.Empty();
						return;
					}
					FFileHelper::SaveStringToFile(FileContents, *OutFilePath);
				}
			}
		})
		.OnInvalidateCachedPackages_Lambda([SolarisEditorRef]()
		{
			if (SolarisEditorRef)
			{
				SolarisEditorRef->InvalidateCachedAllVersePackages();
			}
		})
		.OnFileActivated(FOnVerseFileActivated::CreateRaw(this, &FSolarisEditorModule::OnOpenWithVSCodeRequested));

	SolarisEditor->VerseExplorers.Add(Explorer);

	// Seeds the new explorer with the current project name and workspace folders. Explorers that were
	// already up to date no-op inside SetWorkspaceFolders, so their trees and expansion state survive.
	SolarisEditor->UpdateVerseExplorerV2();

	return Explorer;
}

TSharedRef<SDockTab> FSolarisEditorModule::OpenVisualVerseTab(const TSharedPtr<SWindow> OwnerWindow, bool &bSuccess, uLang::EVersaTilesIdeLayout InDisplayType)
{
	const bool bOnlyOpenExplorer = InDisplayType == uLang::EVersaTilesIdeLayout::VerseExplorerOnly;
	const ETabRole TabRole = bOnlyOpenExplorer ? ETabRole::NomadTab : ETabRole::MajorTab;
	const TSharedRef<SDockTab> DockTab = SNew(SDockTab).TabRole(TabRole).AddMetaData(FDriverMetaData::Id(IVersaTilesIde::VisualVerseEditorTabName));

	// VerseExplorer v2.0 path
	if (bUseVerseExplorer2 && bOnlyOpenExplorer)
	{
		DockTab->SetContent(CreateVerseExplorer());

		bSuccess = true;
		return DockTab;
	}

	// Legacy VersaTilesIde path
	ISolarisModule& SolModule = ISolarisModule::Get();
	// NOTE: (YiLiangSiew) The `ISolarisLoadCompilerModule` should have been loaded by this point as part of the `FSolarisEditorModule` startup, but just in case it was
	// unloaded halfway manually, we make sure it's loaded here.
	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	TSharedPtr<ISolarisIde> EditorIde = CompilerModule.GetEditorIde();
	if (!EditorIde.IsValid())
	{
		bSuccess = false;
		return DockTab;
	}

	FSolarisEditor* SolarisEditorRef = SolarisEditor.Get();
	FVisualVerseBuildDelegates Config;
	if (SolarisEditorRef)
	{
		Config.VerseRebuild_Delegate.BindRaw(SolarisEditorRef, &FSolarisEditor::BuildScripts, ISolarisEditorModule::EBuildScriptsInstigator::User);
		Config.VerseFileAction_Delegate.BindRaw(SolarisEditorRef, &FSolarisEditor::BuildScriptsOnAssetRegistryVerseFileAction);
		Config.InvalidateCachedAllVersePackages_Delegate.BindRaw(SolarisEditorRef, &FSolarisEditor::InvalidateCachedAllVersePackages);
		Config.NewVerseTemplate_Delegate.BindRaw(SolarisEditorRef, &FSolarisEditor::PromptWithVerseTemplates);
	}

	const uLang::CUTF8String VerseProjectFilePath = SolarisEditor->GenerateProjectFilePath();
	const TSharedRef<IVersaTilesIde> LocalVersaTilesIde = SolModule.MakeVplIde(VerseProjectFilePath, "", InDisplayType, DockTab, Config, OwnerWindow);
	SolarisEditor->VersaTilesIde = LocalVersaTilesIde;
	LocalVersaTilesIde->GetVersaTilesTab()->SetContent(SolarisEditor->VersaTilesIde.Pin()->AsWidget().ToSharedRef());
	LocalVersaTilesIde->OnOpenWithVSCodeRequested.BindRaw(this, &FSolarisEditorModule::OnOpenWithVSCodeRequested);
	LocalVersaTilesIde->UpdateProjectSourcePath(VerseProjectFilePath, SolarisEditor->ProjectContentDirs);
	bSuccess = true;
	
	return DockTab;
}

TSharedPtr<IVersaTilesIde> FSolarisEditorModule::GetVisualVerseIDE()
{
	if (this->SolarisEditor.IsValid())
	{
		if (this->SolarisEditor->VersaTilesIde.IsValid())
		{
			return this->SolarisEditor->VersaTilesIde.Pin();
		}
	}
	return nullptr;
}

FString FSolarisEditorModule::GetVSCodeExecutablePath(bool* bOutIsUserInstall) const
{
	FString VSCodeInstalledPath;
#if PLATFORM_WINDOWS
	// Note: This code is adapted from FVisualStudioCodeSourceCodeAccessor::RefreshAvailability(), see there for additional context
	FString IDEPath;

	static const FString InsiderVSCodeKey{ "SOFTWARE\\Classes\\Applications\\Code - Insiders.exe\\shell\\open\\command\\" };
	static const FString VSCodeKey{ "SOFTWARE\\Classes\\Applications\\Code.exe\\shell\\open\\command\\" };

	/// Convenience function to format the full filename for the VS Code executable on-disk.
	/// Returns `true` if the file exists on-disk, `false` otherwise.
	auto CheckForBatchScriptProc = [&IDEPath, &VSCodeInstalledPath]() -> bool
	{
		static const FRegexPattern Pattern(TEXT("\"(.*)\" \".*\""));
		FRegexMatcher Matcher(Pattern, IDEPath);
		if (Matcher.FindNext())
		{
			// NOTE: If VS Code decides to change this in the future, this needs to be updated to stay in sync.
			VSCodeInstalledPath = FPaths::GetPath(Matcher.GetCaptureGroup(1)) / TEXT("bin") / TEXT("code.cmd");
			FPaths::NormalizeFilename(VSCodeInstalledPath);
		}
		// Fallback to checking if this was renamed to the Insiders' build shortcut.
		if (!FPaths::FileExists(VSCodeInstalledPath))
		{
			VSCodeInstalledPath = FPaths::GetPath(Matcher.GetCaptureGroup(1)) / TEXT("bin") / TEXT("code-insiders.cmd");
			FPaths::NormalizeFilename(VSCodeInstalledPath);
			return FPaths::FileExists(VSCodeInstalledPath);
		}
		else
		{
			return true;
		}
	};

	/// Convenience function to check if the VS Code registry key exists,
	/// and whether or not it is a user key, or a local machine key.
	/// Returns `true` if the registry key can be found, `false` otherwise.
	auto CheckIsUserInstallProc = [&IDEPath, bOutIsUserInstall](const TCHAR* Key) -> bool
	{
		if (FWindowsPlatformMisc::QueryRegKey(HKEY_CURRENT_USER, Key, TEXT(""), IDEPath))
		{
			if (bOutIsUserInstall)
			{
				*bOutIsUserInstall = true;
			}
			return true;
		}
		else if (FWindowsPlatformMisc::QueryRegKey(HKEY_LOCAL_MACHINE, Key, TEXT(""), IDEPath))
		{
			if (bOutIsUserInstall)
			{
				*bOutIsUserInstall = false;
			}
			return true;
		}
		else
		{
			return false;
		}
	};

	if (UVerseEditorSettings::UseInsidersVSCodeIfAvailable())
	{
		if (CheckIsUserInstallProc(*InsiderVSCodeKey) && CheckForBatchScriptProc())
		{
			return VSCodeInstalledPath;
		}
	}

	{
		if (CheckIsUserInstallProc(*VSCodeKey) && CheckForBatchScriptProc())
		{
			return VSCodeInstalledPath;
		}
	}
	
	return "";
#else
	// `GetVSCodeExecutablePath` is not yet implemented on this platform.
	return "";
#endif
}

// Todo: SOL-1804: Programmatically Find VerseTile.exe
FString FSolarisEditorModule::GetVPLExecutablePath() const
{
	FString VPLPath = FPaths::EngineDir();
	VPLPath.Append(TEXT("/Restricted/NotForLicensees/Binaries/Win64/VersaTile.exe"));
	return VPLPath;
}

bool FSolarisEditorModule::FindVerseClassLocationInCurrentProject(const UClass* Class, Verse::Vst::TNodePtr<Verse::Vst::Node>& OutNode, FString& OutPath) const
{
	AutoRTFM::UnreachableIfClosed("#jira SOL-8416");

	if (!Class)
	{
		return false;
	}

	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	TSharedPtr<ISolarisIde> EditorIde = CompilerModule.GetEditorIde();
	if (!EditorIde)
	{
		return false;
	}

	uLang::TSPtr<uLang::CProgramBuildManager> BuildManager = EditorIde->GetBuildManager();
	if (!BuildManager.IsValid())
	{
		return false;
	}

	const Verse::Vst::TNodePtr<Verse::Vst::Project>& VstProject = BuildManager->GetProjectVst();
	if (!VstProject.IsValid() || FULangConversionUtils::ULangStrToFString(VstProject->GetName()) != GetProjectName())
	{
		return false;
	}

	const FString& QueryDefinitionName = Class->GetName();
	if (!uLang::VerseAssist::FindDefinition(VstProject.AsRef(), FULangConversionUtils::FStringToULangStr(QueryDefinitionName), OutNode))
	{
		return false;
	}

	OutPath = FULangConversionUtils::ULangStrToFString(OutNode->GetSnippetPath());
	return true;
}

bool FSolarisEditorModule::CanOpenVerseClassInCurrentProject(const UClass* VerseClass) const
{
	AutoRTFM::UnreachableIfClosed();
	if (VerseClass)
	{
		Verse::Vst::TNodePtr<Verse::Vst::Node> OutNode;
		FString OutPath;
		return FindVerseClassLocationInCurrentProject(VerseClass, OutNode, OutPath);
	}
	return false;
}

static bool ShouldBuildAll(ISolarisEditorModule::EBuildScriptsInstigator BuildInstigator)
{
	if (ISolarisEditorModule::IsUserInitiated(BuildInstigator))
	{
#if WITH_VERSE_VM
		const int32 UseFingerprintsValue = false;
#else
		const int32 UseFingerprintsValue = Verse::CVarUseIncrementalBuildFingerprints.GetValueOnAnyThread();
#endif
		return !UseFingerprintsValue;
	}
	return Verse::CVarCreateCompatConstraintPackages.GetValueOnAnyThread();
}

TSharedPtr<FSolBuildResults> FSolarisEditorModule::BuildScriptsWithResults(const EBuildScriptsInstigator BuildInstigator)
{
	AutoRTFM::UnreachableIfClosed();
	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	if (!CompilerModule.IsBuildingAllowed())
	{
		return {};
	}

	// Each in-editor Verse build is one Verse Iteration Times capture.
	VERSE_ITERATION_CAPTURE(BuildScriptsWithResults);
	
	LastBuildScriptsInstigator = BuildInstigator;

	if (GEditor)
	{
		// Verse classes can be selected in the editor and then deleted during a recompile.
		// Deselect all verse classes to avoid any dangling references to dead classes.
		if (USelection* SelectedObjects = GEditor->GetSelectedObjects())
		{
			SelectedObjects->DeselectAll(UVerseClass::StaticClass());
		}
	}

	// Disable Auto-Save while building. We don't use a scope guard here because we only want
	// to reenable the auto-saver after a successful build via OnScriptBuildComplete()
	SolarisEditor->SuspendAutoSaveGuard = MakeUnique<FPackageAutoSaverScopeGuard>();

	// We send notifications regarding build state to the VerseWorkflowServer so other applications stay in sync with UEFN
	IVerseWorkflowServerModule& VerseWorkflowServerModule = IVerseWorkflowServerModule::Get();
	VerseWorkflowServerModule.UpdateBuildState(VerseWorkflowProtocol::EBuildState::Building);

	// Adding a slow task so that users know what the editor is doing.
	// It only shows progress and never prompts, so scripted builds show it too.
	const int32 TotalPhases = static_cast<int32>(uLang::EBuildPhase::Num);
	FScopedSlowTask RebuildSlowTask(TotalPhases, LOCTEXT("BuildScripts.SlowTask", "Compiling Verse..."));
	if (ISolarisEditorModule::IsUserInitiated(BuildInstigator) || ISolarisEditorModule::IsUnattended(BuildInstigator))
	{
		RebuildSlowTask.MakeDialog();
	}

	const FDelegateHandle BuildStatisticHandle = CompilerModule.OnBuildStatistic().AddLambda(
		[&RebuildSlowTask, TotalPhases](const TSharedRef<FSolBuildResults>&, const uLang::SBuildEventInfo& EventInfo)
		{
			if (EventInfo.Type != uLang::EBuildEvent::PhaseStarted)
			{
				return;
			}

			const int32 PhaseIndex = static_cast<int32>(EventInfo.Int32);
			if (!ensure(PhaseIndex >= 0 && PhaseIndex < TotalPhases))
			{
				return;
			}

			if (IsInGameThread())
			{
				const float EnteredWork = RebuildSlowTask.CompletedWork + RebuildSlowTask.CurrentFrameScope;
				const int32 Target = PhaseIndex + 1;
				// Make sure to only increment progress when we're entering a later phase.
				if (static_cast<float>(Target) > EnteredWork)
				{
					RebuildSlowTask.EnterProgressFrame(static_cast<float>(Target) - EnteredWork);
				}
			}
		});

	// Unbind on every exit path;
	ON_SCOPE_EXIT
	{
		CompilerModule.OnBuildStatistic().Remove(BuildStatisticHandle);
	};
	TSharedPtr<FSolBuildResults> BuildResults;

	do
	{
		{
			VERSE_ITERATION_SCOPE(OnPreBuildScripts_Broadcast);
			OnPreBuildScripts().Broadcast();
		}
		ISolarisLoadCompilerModule::FBuildParams BuildParams;
		if (ShouldBuildAll(LastBuildScriptsInstigator))
		{
			BuildParams.BuildMode = ISolarisLoadCompilerModule::EBuildMode::All;
		}
		BuildResults = CompilerModule.RequestRebuild(BuildParams);
		OnBuildScriptsButtonPressed().Broadcast();
		if (!BuildResults)
		{
			SolarisEditor->CurrentBuildScriptsIcon = &SolarisEditor->BuildScriptsErrorIcon;
			return {};
		}
	} while (!BuildResults->HasBuildFailures() && [this]
		{
			VERSE_ITERATION_SCOPE(DoReferencesToOutdatedClassesExist);
			return DoReferencesToOutdatedClassesExist();
		}());
	return BuildResults;
}

bool FSolarisEditorModule::BuildScripts(const EBuildScriptsInstigator BuildInstigator)
{
	const TSharedPtr<FSolBuildResults> BuildResults = BuildScriptsWithResults(BuildInstigator);
	return BuildResults.IsValid() && !BuildResults->HasBuildFailures();
}

bool FSolarisEditorModule::BuildAssetsDigest()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisEditorModule::BuildAssetsDigest);

	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	const TSharedPtr<FSolBuildResults> BuildResults = CompilerModule.RequestRebuildAssetDigest();
	if (!BuildResults)
	{
		SolarisEditor->CurrentBuildScriptsIcon = &SolarisEditor->BuildScriptsErrorIcon;
		return false;
	}
	return BuildResults->BuildDiagnostics.Num() == 0;
}

void FSolarisEditorModule::SuspendVerseClassContentBrowserAliasRebuilds()
{
	if (VerseAliasManager)
	{
		VerseAliasManager->SuspendRebuildAliases();
	}
}

void FSolarisEditorModule::ResumeVerseClassContentBrowserAliasRebuilds()
{
	if (VerseAliasManager)
	{
		VerseAliasManager->ResumeRebuildAliases();
	}
}

const uLang::TArray<uLang::FSolLocalizationInfo>* FSolarisEditorModule::GetLocalizationInfo(const uLang::CUTF8String& Name)
{
	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	return CompilerModule.GetLocalizationInfo(Name);
}

const uLang::TArray<uLang::FSolLocalizationInfo>* FSolarisEditorModule::GetStringInfo(const uLang::CUTF8String& Name)
{
	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	return CompilerModule.GetStringInfo(Name);
}

void FSolarisEditorModule::OpenVerseClassInCurrentProject(const UClass* VerseClass) const
{
	AutoRTFM::UnreachableIfClosed();
	if (VerseClass)
	{
		Verse::Vst::TNodePtr<Verse::Vst::Node> OutNode;
		FString OutPath;
		if (FindVerseClassLocationInCurrentProject(VerseClass, OutNode, OutPath))
		{
			int32 Row = static_cast<int32>(OutNode->Whence().BeginRow());
			int32 Column = static_cast<int32>(OutNode->Whence().BeginColumn());
			if (SolarisEditor)
			{
				SolarisEditor->FindWrittenDigestLocation(*OutNode, OutPath, Row, Column);
			}
			ISolarisEditorModule::Get().EditVerseFile(OutPath, Row + 1, Column + 1); //(jcotton) it seems node locuses are 0 indexed whereas file-lines are not. Thus, add 1.
		}
	}
}

void FSolarisEditorModule::OnAllModuleLoadingPhasesComplete()
{
	if (GIsEditor && !IsRunningCommandlet())
	{
		// @note Solaris plugin is in a different location in cooked vs uncooked builds
		USolEditorUserSettings::AddNativeScriptTemplateDirectory(FPaths::Combine(FPaths::EngineDir(), TEXT("Plugins/Solaris/ScriptTemplates")));

		// Activate the Content Browser integration (now that editor subsystems are available)
		if (SolarisEditor->VerseFileDataSource)
		{
			if (UContentBrowserDataSubsystem* ContentBrowserDataSubsystem = IContentBrowserDataModule::Get().GetSubsystem())
			{
				ContentBrowserDataSubsystem->ActivateDataSource("VerseData");
			}
		}
		SolarisEditor->bEditorLoadingComplete = true;
	}
}

void FSolarisEditorModule::OnContentPathMounted(const FString& InAssetPath, const FString& InFilesystemPath)
{
	if (SolarisEditor->VerseFileDataSource)
	{
		FString AssetPath = InAssetPath.EndsWith(TEXT("/")) ? InAssetPath.LeftChop(1) : InAssetPath;
		FString FilesystemPath = InFilesystemPath.EndsWith(TEXT("/")) ? InFilesystemPath.LeftChop(1) : InFilesystemPath;
		SolarisEditor->VerseFileDataSource->AddFileMount(*AssetPath, FilesystemPath);
	}
}

void FSolarisEditorModule::OnContentPathDismounted(const FString& InAssetPath, const FString& InFilesystemPath)
{
	if (SolarisEditor->VerseFileDataSource)
	{
		FString AssetPath = InAssetPath.EndsWith(TEXT("/")) ? InAssetPath.LeftChop(1) : InAssetPath;
		SolarisEditor->VerseFileDataSource->RemoveFileMount(*AssetPath);
	}
}

void FSolarisEditorModule::InitializeContentBrowserIntegration()
{
	if (!GIsEditor || IsRunningCommandlet() || !USolEditorUserSettings::GetEnableContentBrowserIntegration())
	{
		return;
	}

	class FVerseFileActions
	{
	public:
		

		static bool ConfigureVerseFileCreation(FString& OutFileBasename, FStructOnScope& OutCreationConfig)
		{
			FVerseTemplateDialogOutput Output;
			if (!SVerseTemplateDialog::Show(LOCTEXT("CreateVerseScriptTitle", "Create Verse Script"), FVerseTemplateDialogOptions(), Output))
			{
				return false;
			}

			OutFileBasename = MoveTemp(Output.BaseFilename);

			FVerseFileCreationConfig CreationConfig;
			CreationConfig.FileContent = MoveTemp(Output.FileContent);
			OutCreationConfig.Initialize(FVerseFileCreationConfig::StaticStruct());
			FVerseFileCreationConfig::StaticStruct()->CopyScriptStruct(OutCreationConfig.GetStructMemory(), &CreationConfig);

			return true;
		}

		static bool CreateVerseFile(const FName InFilePath, const FString& InFilename, const FStructOnScope& CreationConfig)
		{
			if (CreationConfig.GetStructMemory() && CreationConfig.GetStruct() && ensure(CreationConfig.GetStruct()->IsChildOf(FVerseFileCreationConfig::StaticStruct())))
			{
				FVerseFileCreationConfig* VerseFileCreationConfig = (FVerseFileCreationConfig*)CreationConfig.GetStructMemory();
				return FFileHelper::SaveStringToFile(VerseFileCreationConfig->FileContent, *InFilename);
			}
			else
			{
				return FFileHelper::SaveStringToFile(FStringView(), *InFilename);
			}
		}
	};

	ContentBrowserFileData::FFileConfigData FileConfigData;
	{
		ContentBrowserFileData::FDirectoryActions DirectoryActions;
		DirectoryActions.PassesFilter.BindStatic(&ContentBrowserFileData::FDefaultFileActions::ItemPassesFilter, false);
		DirectoryActions.GetAttribute.BindStatic(&ContentBrowserFileData::FDefaultFileActions::GetItemAttribute);
		FileConfigData.SetDirectoryActions(DirectoryActions);

		ContentBrowserFileData::FFileActions FileActions;
		FileActions.TypeExtension = TEXT("verse");
		FileActions.TypeName = FTopLevelAssetPath(TEXT("/Script/Solaris"), TEXT("Verse")); // Not a real type
		FileActions.TypeDisplayName = LOCTEXT("VerseTypeName", "Verse");
		FileActions.TypeShortDescription = LOCTEXT("VerseTypeShortDescription", "Verse Script");
		FileActions.TypeFullDescription = LOCTEXT("VerseTypeFullDescription", "A file used to script using Verse");
		FileActions.DefaultNewFileName = TEXT("new_verse_script");
		FileActions.TypeColor = FColor(201, 185, 29);
		FileActions.DefaultEditVerb = ELaunchVerb::Open;
		FileActions.PassesFilter.BindStatic(&ContentBrowserFileData::FDefaultFileActions::ItemPassesFilter, true);
		FileActions.GetAttribute.BindStatic(&ContentBrowserFileData::FDefaultFileActions::GetItemAttribute);
		FileActions.ConfigureCreation.BindStatic(FVerseFileActions::ConfigureVerseFileCreation);
		FileActions.Create.BindStatic(&FVerseFileActions::CreateVerseFile);
		FileActions.Edit.BindLambda([this](const FName InFilePath, const FString& InFilename) { return EditVerseFile(InFilename); });
		FileConfigData.RegisterFileActions(FileActions);
	}

	SolarisEditor->VerseFileDataSource.Reset(NewObject<UContentBrowserFileDataSource>(GetTransientPackage(), "VerseData"));
	SolarisEditor->VerseFileDataSource->Initialize(FileConfigData);

	TArray<FString> RootPaths;
	FPackageName::QueryRootContentPaths(RootPaths);
	for (const FString& RootPath : RootPaths)
	{
		OnContentPathMounted(RootPath, FPackageName::LongPackageNameToFilename(RootPath));
	}
}

void FSolarisEditorModule::ShutdownContentBrowserIntegration()
{
	if (SolarisEditor->VerseFileDataSource)
	{
		SolarisEditor->VerseFileDataSource->Shutdown();
		SolarisEditor->VerseFileDataSource.Reset();
	}
}


TValueOrError<bool, FText> FSolarisEditorModule::IsPIEAuthorizedInternal(bool bIsSimulateInEditor) const
{
	// Authorized by default and gated by the interactive request (i.e., RequestPIEPermission)
	return MakeValue(true);
}

TValueOrError<bool, FText> FSolarisEditorModule::RequestPIEPermissionInternal(bool bIsSimulateInEditor) const
{
	TSharedRef<IMessageLogListing> BuildMessageLog = SolBuildNotifications::GetDiagnosticMessageLog();
	const bool bHasErrors = (BuildMessageLog->NumMessages(EMessageSeverity::Error) > 0);
	SolarisEditor->BindRebuildDelegate();

	if (!bHasErrors)
	{
		const TSharedPtr<ISolarisRuntime> Runtime = ISolarisLoadCompilerModule::Get().GetWorkingRuntime();

		const bool bHasPendingLinkTasks = Runtime && !Runtime->IsFullyLinked();

		if (!USolEditorUserSettings::GetIgnorePendingLinkTasksOnPIE())
		{
			if (bHasPendingLinkTasks)
			{
				TArray<FSolDiagnostic> PendingLinkTasks;
				Runtime->GetLinkStatus(PendingLinkTasks);

				if (!SolBuildNotifications::ShowBuildErrorModalDialog(PendingLinkTasks, /*bIsLinkErrors =*/true, SolarisEditor->RebuildDelegate, SolarisEditor->ForceLinkDelegate))
				{
					return MakeError(LOCTEXT("UnresolvedLinkTasks", "Unresolved link tasks."));
				}
			}
		}
		else if (bHasPendingLinkTasks)
		{
			SolBuildNotifications::LogBuildMessage(LOCTEXT("UnresolvedPIE", "CAUTION: Running PIE with unresolved link tasks. Script execution will be blocked until the runtime is fully linked (may happen naturally at runtime). As a workaround, you can use the `sol.ForceLink` command to attempt a full link."),
				EMessageSeverity::Info);
		}
	}
	else
	{
		if (!SolBuildNotifications::ShowBuildErrorModalDialog(SolarisEditor->BuildDiagnostics, /*bIsLinkErrors =*/false, SolarisEditor->RebuildDelegate, SolarisEditor->ForceLinkDelegate))
		{
			return MakeError(LOCTEXT("UnresolvedScriptErrors", "Unresolved script errors."));
		}
	}

	return MakeValue(true);
}

bool FSolarisEditorModule::HandleOutOfDateAssets_Internal(const FRequestPlaySessionParams& InPlaySessionParams, TArray<UObject*>& OutAssetsWithErrors) const
{
	// Runs after Play has compiled the dirty Blueprints. Verse code bound to a Blueprint that has been compiled since the
	// last Verse build was built for the Blueprint's previous properties, functions and defaults, and a Verse class
	// derived from it for its previous layout. Only a Verse build rebinds them.
	if (!bBuildStaleVerseBindingsBeforePlay || !ISolarisModule::Get().HasStaleContentBindings())
	{
		return true;
	}
	if (!ISolarisLoadCompilerModule::Get().IsBuildingAllowed())
	{
		UE_LOGF(LogSolarisEditor, Warning, "Blueprints or assets changed since Verse bound to them, but Verse building is not allowed right now; playing with the last Verse build.");
		return true;
	}
	UE_LOGF(LogSolarisEditor, Display, "Blueprints or assets changed since Verse bound to them; building Verse before play.");
	if (!ISolarisEditorModule::Get().BuildScripts(EBuildScriptsInstigator::Unspecified))
	{
		FSlateNotificationManager::Get().AddNotification(FNotificationInfo(LOCTEXT("StaleBindingsBuildFailed", "Play canceled: the Verse build needed after Blueprint changes failed.")));
		return false;
	}
	return true;
}

/**
 * Attempts to find an existing installation of VS Code, along with the bundled installer that we package with UEFN during staging.
 * 
 * @param OutInfo 	The struct that will get filled out with the info about the current environment.
 */
void FSolarisEditorModule::GetVSCodeInstallerInfo(FVisualStudioCodeInstallerInfo& OutInfo) const
{
#if PLATFORM_WINDOWS
	static constexpr auto VSCodeUserSetupWildcard = TEXT("VSCodeUserSetup-x64*.exe");
	static constexpr auto VSCodeSetupWildcard = TEXT("VSCodeSetup-x64*.exe");
	// This is the standard path that **LaunchIt!** uses to store cooked builds.
	static constexpr auto VSCodeCookedBuildFolder = TEXT("../../../CookedBuild/WindowsClient/VSCode");
	// Are we bundled with a VSCode installer?
	const FString BaseDir = FPlatformProcess::BaseDir();
	OutInfo.VSCodeInstallerDir = FPaths::Combine(BaseDir, TEXT("../../../VSCode"));
	if (!FPaths::DirectoryExists(OutInfo.VSCodeInstallerDir))
	{
		// NOTE: (yiliang.siew) For builds that are not deployed from the Epic Games Launcher (i.e. a local build running with cooked data),
		// we also check locally to see if we can find the installer and `.vsix` bundle elsewhere so that developers running locally
		// who do not want to build the extension can still enjoy using the extension in VS Code.
		OutInfo.VSCodeInstallerDir = FPaths::Combine(BaseDir, VSCodeCookedBuildFolder);
	}
	
	// Determine if VSCode is already installed
	OutInfo.bVSCodeIsUserInstall = false;
	OutInfo.VSCodeInstalledPath = GetVSCodeExecutablePath(&OutInfo.bVSCodeIsUserInstall);

	if (!FPaths::DirectoryExists(OutInfo.VSCodeInstallerDir))
	{
		UE_LOGF(LogSolarisEditor, Display, "Unable to find the VS Code installer bundle located at %ls: VS Code will not be able to be automatically installed.", *OutInfo.VSCodeInstallerDir);
	}
	else
	{
		// Scan for VSCode installers
		// NOTE: (yiliang.siew) This would only work for Windows; when we start deploying on other platforms and bundle the installers there, this
		// code will need to be updated as well.
		IFileManager::Get().FindFiles(OutInfo.VSCodeInstallers, *OutInfo.VSCodeInstallerDir, OutInfo.bVSCodeIsUserInstall ? VSCodeUserSetupWildcard : VSCodeSetupWildcard);
		if (OutInfo.VSCodeInstallers.Num() != 1 && OutInfo.VSCodeInstalledPath.IsEmpty())
		{
			UE_LOGF(LogSolarisEditor, Warning, "Unable to find any suitable VS Code installers in the directory: %ls: VS Code will not be able to be automatically installed.", *OutInfo.VSCodeInstallerDir);
		}
	}
	// Grab version of installed VSCode versus VSCode installers for comparison in CheckVSCodePrerequisitesAndPrompt()
	if (!OutInfo.VSCodeInstalledPath.IsEmpty() && !OutInfo.VSCodeInstallers.IsEmpty())
	{
		OutInfo.InstalledMajor = 0;
		OutInfo.InstalledMinor = 0;
		OutInfo.InstallerMajor = 0;
		OutInfo.InstallerMinor = 0;
		// Yes - check version
		int32 ReturnCode = -1;
		FString StdOut, StdErr;
		FPlatformProcess::ExecProcess(*OutInfo.VSCodeInstalledPath, TEXT("--version"), &ReturnCode, &StdOut, &StdErr);
		TArray<FString> InstalledParts;
		StdOut.ParseIntoArray(InstalledParts, TEXT("."));
		if (InstalledParts.Num() >= 2)
		{
			// The response has the format <major>.<minor>.<misc_chars>
			OutInfo.InstalledMajor = FCString::Atoi(*InstalledParts[0]);
			OutInfo.InstalledMinor = FCString::Atoi(*InstalledParts[1]);

			// The installer name has the format VSCodeSetup_x64-<major>.<minor>.exe
			TArray<FString> InstallerSplit;
			OutInfo.VSCodeInstallers[0].ParseIntoArray(InstallerSplit, TEXT("-"));
			if (InstallerSplit.Num() == 2)
			{
				TArray<FString> InstallerParts;
				InstallerSplit[1].ParseIntoArray(InstallerParts, TEXT("."));
				if (InstallerParts.Num() == 3)
				{
					OutInfo.InstallerMajor = FCString::Atoi(*InstallerParts[0]);
					OutInfo.InstallerMinor = FCString::Atoi(*InstallerParts[1]);
				}
			}
		}
	}
#endif
// UEFN isn't deployed on other desktop platforms yet, but if/when it does, this will need to be updated.
}

// Reads <PackageManifest><Metadata><Identity Version="X.Y.Z"/> from extension.vsixmanifest inside
// the given .vsix (a renamed zip archive). Returns empty on any failure.
static FString GetVSIXExtensionVersion(const FString& VsixPath)
{
	if (!FPaths::FileExists(VsixPath))
	{
		return FString();
	}

	IFileHandle* FileHandle = FPlatformFileManager::Get().GetPlatformFile().OpenRead(*VsixPath);
	if (!FileHandle)
	{
		return FString();
	}

	// FZipArchiveReader takes ownership of the file handle.
	FZipArchiveReader Reader(FileHandle);
	TArray<uint8> ManifestBytes;
	if (!Reader.IsValid() || !Reader.TryReadFile(TEXTVIEW("extension.vsixmanifest"), ManifestBytes))
	{
		return FString();
	}

	FString ManifestContent;
	FFileHelper::BufferToString(ManifestContent, ManifestBytes.GetData(), ManifestBytes.Num());

	FXmlFile Xml(ManifestContent, EConstructMethod::ConstructFromBuffer);
	const FXmlNode* Root = Xml.IsValid() ? Xml.GetRootNode() : nullptr;
	const FXmlNode* Metadata = Root ? Root->FindChildNode(TEXT("Metadata")) : nullptr;
	const FXmlNode* Identity = Metadata ? Metadata->FindChildNode(TEXT("Identity")) : nullptr;
	return Identity ? Identity->GetAttribute(TEXT("Version")) : FString();
}

VerseWorkflowProtocol::SExtensionVersionInfoParams FSolarisEditorModule::GetVerseExtensionVsixInfo() const
{
	VerseWorkflowProtocol::SExtensionVersionInfoParams Result;

	FVisualStudioCodeInstallerInfo Info = {};
	GetVSCodeInstallerInfo(Info);
	if (Info.VSCodeInstallerDir.IsEmpty())
	{
		return Result;
	}

	const FString VsixPath = FPaths::Combine(Info.VSCodeInstallerDir, TEXT("Verse.vsix"));
	if (!FPaths::FileExists(VsixPath))
	{
		return Result;
	}

	// ConvertRelativePathToFull calls NormalizeFilename, which already converts '\' to '/', so the
	// resulting path is a valid JSON string without further backslash escaping.
	const FString FullPath = FPaths::ConvertRelativePathToFull(VsixPath);
	Result.VsixPath = uLang::CUTF8String(TCHAR_TO_UTF8(*FullPath));
	const FString Version = GetVSIXExtensionVersion(VsixPath);
	Result.ExpectedVersion = uLang::CUTF8String(TCHAR_TO_UTF8(*Version));
	return Result;
}

bool FSolarisEditorModule::CheckVSCodePrerequisitesAndPrompt(FString& OutVSCodeInstalledPath) const
{
	//(jcotton) We only check the VSCode installation, version, and force-update the extension on first call during a session
	if (CVarCheckVSCodePrerequisites->GetBool())
	{
		CVarCheckVSCodePrerequisites->Set(false);
	}
	else
	{
		return true;
	}

	FVisualStudioCodeInstallerInfo Info = {};
	GetVSCodeInstallerInfo(Info);

	// Since we distribute a VS Code installer with UEFN, this branch should only be encountered when an end-user is
	// running an uncooked build of UEFN.
	if (Info.VSCodeInstallers.Num() == 0 && Info.VSCodeInstalledPath.IsEmpty())
	{
		FFormatNamedArguments VSCodeNotFoundTextArgs;
		VSCodeNotFoundTextArgs.Add(TEXT("DownloadUrl"), FText::AsCultureInvariant(TEXT("https://code.visualstudio.com/download")));

		const FText VSCodeNotFoundText = FText::Format(NSLOCTEXT("VSCodeNotFound", "WarningText",
			"Unreal Editor for Fortnite requires Microsoft Visual Studio Code to be installed to edit Verse code with Verse language support features. "
			"It appears you do not have it installed and there is no installer present in your current editor. Please go to <a id=\"download_url\" href=\"{DownloadUrl}\" style=\"Common.GotoBlueprintHyperlink\">{DownloadUrl}</> and download the latest "
			"version for your operating system and restart the editor if you want language support."), VSCodeNotFoundTextArgs);

		const TSharedRef<SCustomDialog> VSCodeNotFoundDialog = SNew(SCustomDialog)
			.Title(NSLOCTEXT("VSCodeNotFound", "WarningTitle", "No VSCode installation or installer found!"))
			.Icon(FAppStyle::Get().GetBrush("Icons.WarningWithColor.Large"))
			.IconDesiredSizeOverride(FVector2D(24.0f, 24.0f))
			.HAlignIcon(HAlign_Left)
			.VAlignIcon(VAlign_Top)
			.RootPadding(16.0f)
			.HAlignContent(HAlign_Fill)
			.VAlignContent(VAlign_Fill)
			.ContentAreaPadding(FMargin(16.0f, 0.0f, 0.0f, 0.0f))
			.Content()
			[
				SNew(SBox)
				.WidthOverride(550.0f)
				[
					SNew(SRichTextBlock)
					.Text(VSCodeNotFoundText)
					.AutoWrapText(true)
					+ SRichTextBlock::HyperlinkDecorator(TEXT("download_url"), FSlateHyperlinkRun::FOnClick::CreateLambda([](const FSlateHyperlinkRun::FMetadata& Metadata)
					{
						const FString* HyperlinkUrl = Metadata.Find(TEXT("href"));
						if (!HyperlinkUrl)
						{
							return;
						}

						FPlatformProcess::LaunchURL(**HyperlinkUrl, nullptr, nullptr);
					}))
				]
			]
			.BeforeButtons()
			[
				SNew(SButton)
					.ButtonStyle(FAppStyle::Get(), "SimpleButton")
					.OnClicked_Lambda([VSCodeNotFoundText]{
						FPlatformApplicationMisc::ClipboardCopy(*VSCodeNotFoundText.ToString());
						return FReply::Handled();
					})
					.ToolTipText(NSLOCTEXT("VSCodeNotFound", "CopyMessageTooltip", "Copy the text in this message to the clipboard (CTRL+C)"))
					.ContentPadding(2.f)
					.Content()
					[
						SNew(SImage)
						.Image(FAppStyle::Get().GetBrush("Icons.Clipboard"))
						.ColorAndOpacity(FSlateColor::UseForeground())
					]
			]
			.Buttons({ SCustomDialog::FButton(NSLOCTEXT("VSCodeNotFound", "PrimaryButtonText", "OK")).SetPrimary(true) });

		VSCodeNotFoundDialog->ShowModal();
		return false;
	}

	if (Info.VSCodeInstallers.Num() == 1)
	{
		// Is VSCode installed?
		if (!Info.VSCodeInstalledPath.IsEmpty())
		{
			// Does the installer have a higher version than the installed VSCode?
			if (Info.InstalledMajor > 0 && Info.InstalledMinor > 0 && Info.InstallerMajor > 0 && Info.InstallerMinor > 0 && (Info.InstallerMajor > Info.InstalledMajor || (Info.InstallerMajor == Info.InstalledMajor && Info.InstallerMinor > Info.InstalledMinor)))
			{
				// Yes, nag user to update
				EAppReturnType::Type Choice = FMessageDialog::Open(EAppMsgType::YesNo,
					EAppReturnType::Yes,
					FText::Format(
						LOCTEXT("VSCodeUpdateRequest", "Verse language support features require Microsoft Visual Studio Code version {0}.{1}, but you have {2}.{3}. Would you like to update now?"), 
						{ Info.InstallerMajor, Info.InstallerMinor, Info.InstalledMajor, Info.InstalledMinor }),
					LOCTEXT("VSCodeUpdateTitle", "Update Visual Studio Code?"));

				if (Choice == EAppReturnType::Yes)
				{
					// Invoke installer
					int32 ReturnCode = -1;
					FString StdOut, StdErr;
					FPlatformProcess::ExecProcess(*FPaths::Combine(Info.VSCodeInstallerDir, Info.VSCodeInstallers[0]), TEXT(""), &ReturnCode, &StdOut, &StdErr);
				}
			}
		}
		else
		{
			// No - nag user to install it
			EAppReturnType::Type Choice = FMessageDialog::Open(EAppMsgType::YesNo,
				EAppReturnType::Yes,
				LOCTEXT("VSCodeInstallRequest", 
					"Unreal Editor for Fortnite requires Microsoft Visual Studio Code to be installed to edit Verse code with Verse language support features. "\
					"It appears that you do not have it installed. Would you like to install it now?"),
				LOCTEXT("VSCodeInstallTitle", "Install Visual Studio Code?"));

			if (Choice == EAppReturnType::Yes)
			{
				// Invoke installer
				int32 ReturnCode = -1;
				FString StdOut, StdErr;
				FPlatformProcess::ExecProcess(*FPaths::Combine(Info.VSCodeInstallerDir, Info.VSCodeInstallers[0]), TEXT(""), &ReturnCode, &StdOut, &StdErr);
			}
		}
	}

	OutVSCodeInstalledPath = GetVSCodeExecutablePath();

	// Does the executable now exist?
	if (FPaths::FileExists(OutVSCodeInstalledPath))
	{
		// Yes, as a courtesy to developers, check if we have a developer version of the extension already installed
		// Note: On each Windows, Mac and Linux, the "UserDir" points to the "Documents" folder and the home directory is one up from that
		FString ExtensionsFolder = FString(FPlatformProcess::UserDir()) / TEXT("..") / TEXT(".vscode") / TEXT("extensions");
		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

		bool bDevelopmentVersionExists = false;
		PlatformFile.IterateDirectory(*ExtensionsFolder, [&PlatformFile, &bDevelopmentVersionExists](const TCHAR* Pathname, bool bIsDirectory)
		{
			if (PlatformFile.IsSymlink(Pathname) == ESymlinkResult::Symlink)
			{
				bDevelopmentVersionExists = true;
				return false;
			}
			return true;
		});

		bool bVerseExtensionInstalled = false;
		if (!bDevelopmentVersionExists)
		{
			// NOTE: (yiliang.siew) If the LSP is already running, attempt to terminate it first, along
			// with its parent VS Code session. We do this because we want to force the end-user to launch
			// a fresh session of VS Code, which in turn will launch the LSP again instead of having the old
			// one hanging around in cases where the forced re-install of the Verse extension doesn't trigger a
			// reload in VS Code.
			// TODO: (yiliang.siew) Once we have communication between VS Code and the LSP working directly,
			// we can trigger the reload through there and not have to terminate the sessions in this manner.
			while (true)
			{
				TArray<uint32> ProcessesToTerminate = FindRunningVSCodeLSPProcs();
				if (ProcessesToTerminate.IsEmpty())
				{
					break;
				}
				const EAppReturnType::Type UserSelection = FMessageDialog::Open(EAppMsgType::CancelRetryContinue,
					LOCTEXT("Existing instance(s) of the Verse language server were found. In order to continue installing the Verse extension for Visual Studio Code, all existing sessions of VS Code (and the language server) must first be closed.\n",
						"Would you like to continue?\n"
						"Select [Continue] to attempt to close all existing language servers associated with the Verse VS Code extension. This will also close all VS Code sessions that launched those servers.\n"
						"You may also close your existing sessions manually, and select [Retry] to check again.\n"
						"Hitting [Cancel] will abort installation of the Verse VS Code extension.\n"),
					LOCTEXT("TerminateExistingLSPProcs", "Terminate existing language servers?"));

				if (UserSelection == EAppReturnType::Type::Cancel)
				{
					return false;
				}
				else if (UserSelection == EAppReturnType::Type::Continue)
				{
					for (const uint32 PID : ProcessesToTerminate)
					{
						// NOTE: (yiliang.siew) Check right before terminating the process just in case the handle was invalidated between
						// enumerating the PIDs and getting to this point.
						FProcHandle CurrentHandle = FPlatformProcess::OpenProcess(PID);
						if (CurrentHandle.IsValid())
						{
							FPlatformProcess::TerminateProc(CurrentHandle, true);
							FPlatformProcess::CloseProc(CurrentHandle);
						}

						// NOTE: (yiliang.siew) Now check if the process(es) were really terminated properly;
						// if not, re-prompt the user to do so manually.
						continue;
					}
				}
			}

			// No, (re-)install Verse extension
			FString VerseExtensionVsixPath = FPaths::Combine(Info.VSCodeInstallerDir, TEXT("Verse.vsix"));
			int32 ReturnCode = -1;
			FString StdOut, StdErr;
			bVerseExtensionInstalled = FPlatformProcess::ExecProcess(*OutVSCodeInstalledPath, *FString::Format(TEXT("--force --install-extension \"{0}\""), { VerseExtensionVsixPath }), &ReturnCode, &StdOut, &StdErr);
			
			if (!bVerseExtensionInstalled)
			{
				UE_LOGF(LogSolarisEditor, Warning, "ExecProcess returns %d for Verse.vsix install", ReturnCode);
				UE_LOGF(LogSolarisEditor, Warning, "  StdOut: %ls", *StdOut);
				UE_LOGF(LogSolarisEditor, Warning, "  StdErr: %ls", *StdErr);
			}
		}

		bool bLoreExtensionInstalled = false;
		{
			// (re-)install Lore extension
			FString LoreExtensionVsixPath = FPaths::Combine(Info.VSCodeInstallerDir, TEXT("Lore.vsix"));
			int32 ReturnCode = -1;
			FString StdOut, StdErr;
			bLoreExtensionInstalled = FPlatformProcess::ExecProcess(*OutVSCodeInstalledPath, *FString::Format(TEXT("--force --install-extension \"{0}\""), { LoreExtensionVsixPath }), &ReturnCode, &StdOut, &StdErr);

			if (!bLoreExtensionInstalled)
			{
				UE_LOGF(LogSolarisEditor, Warning, "ExecProcess returns %d for Lore.vsix install", ReturnCode);
				UE_LOGF(LogSolarisEditor, Warning, "  StdOut: %ls", *StdOut);
				UE_LOGF(LogSolarisEditor, Warning, "  StdErr: %ls", *StdErr);
			}
		}

		return bVerseExtensionInstalled && bLoreExtensionInstalled;
	}
	// This branch is executed if VS Code's installed location could not be determined.
	return false;
}

// The stand-in for a dead class of a content package: a property-bag type at the class's old path, under a stand-in for
// its parent if that is gone too, that holds the class's instances and references until a class is generated at the
// path again. None for a class of any other kind of package (a VNI package's, say), or for a class whose path a type of
// another kind holds now (a struct the class was turned into with its name kept, say).
static UVerseClass* FindOrCreatePlaceholderForDeadClass(UVerseClass* DeadClass, const FTopLevelAssetPath& DeadClassPath)
{
	EVersePackageType PackageType;
	Verse::FPackageName::GetVersePackageNameFromUPackagePath(DeadClassPath.GetPackageName(), &PackageType);
	if (PackageType != EVersePackageType::Content)
	{
		return nullptr;
	}
	UPackage* DeadClassPackage = FindPackage(nullptr, *DeadClassPath.GetPackageName().ToString());
	if (!DeadClassPackage)
	{
		return nullptr;
	}
	// The placeholder type is made at the path, or returned from it when a class of the dead class's kind is there already.
	// A type of another kind there, a struct or an enum the class was turned into with its name kept, would be replaced,
	// which object allocation refuses with a fatal error; it keeps the path, and the dead class keeps its references.
	UObject* const PathHolder = StaticFindObjectFast(UObject::StaticClass(), DeadClassPackage, DeadClassPath.GetAssetName());
	if (PathHolder && !PathHolder->IsA(DeadClass->GetClass()))
	{
		return nullptr;
	}
	UClass* SuperClass = UE::FPropertyBagRepository::FindOrCreatePropertyBagPlaceholderSuperClass(DeadClass);
	UVerseClass* Placeholder = CastChecked<UVerseClass>(UE::FPropertyBagRepository::FindOrCreatePropertyBagPlaceholderType(
		DeadClassPackage, DeadClass->GetClass(), DeadClassPath.GetAssetName(), DeadClass->GetFlags() & ~RF_Transient, SuperClass));
	Placeholder->SolClassFlags = DeadClass->SolClassFlags;
	return Placeholder;
}

bool FSolarisEditorModule::DoReferencesToOutdatedClassesExist()
{
	using namespace SolarisEditorPrivate;

	if (SolarisEditorPrivate::RemoveReferencesToVerseDeadClassesEnabled == 0)
	{
		return false;
	}

	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	TSharedPtr<ISolarisRuntime> Runtime = CompilerModule.GetWorkingRuntime();
	if (!Runtime)
	{
		// We need Solaris runtime to be able to pass active dead classes to the reinstancer
		return false;
	}

	// First make sure stale classes are GC'd
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

	TSet<UObject*> AllDeadInstances;
	GatherAllDeadInstances(AllDeadInstances);

	// Under the Verse UObject binding, Blueprints hold Verse classes directly: a variable or a pin typed to one, a class
	// default, a cast. A class that died with no instances but with such references is reached by nothing below, which
	// finds dead classes through their instances, and the references would stay on it. It gets the stand-in at its old
	// path that a dead class with instances gets, and the references move to the stand-in; a class generated at the path
	// again takes over from the stand-in as from any class it replaces. A collection took every dead class nothing refers
	// to, so a dead class still here is referenced.
	const bool bStandInForReferencedDeadClasses = UE::Private::GIsVerseUObjectBindingActive
		&& UE::FPropertyBagRepository::IsPropertyBagPlaceholderObjectFeatureEnabled(UE::FPropertyBagRepository::EPlaceholderObjectFeature::ReplaceDeadClassInstanceTypes);
	TArray<UVerseClass*> DeadClasses;
	if (bStandInForReferencedDeadClasses)
	{
		GatherDeadClasses(DeadClasses);
	}

	bool bRemoveReferencesToOutdatedClassesCalled = false;
	if (AllDeadInstances.Num() || DeadClasses.Num())
	{
		// Only for dead instances, as before dead classes were looked at: a dead class with no instances needs only the
		// stand-in below, and is not worth the user's undo history.
		if (GEditor && AllDeadInstances.Num())
		{
			// When we get here it might be because the selection or undo buffer refer to no longer existing Verse properties or classes
			// So to be safe, make sure no editor systems are holding onto instances of the dead verse classes that we are trying to delete
			GEditor->SelectNone(/*bNoteSelectionChange = */true, /*bDeselectBSPSurfs = */true);
			GEditor->ResetTransaction(LOCTEXT("VerseRemoveReferencesToOutdatedClasses", "Verse Remove References To Outdated Classes"));
			// Then collect garbage again, and look for dead class instances once more
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			AllDeadInstances.Reset();
			GatherAllDeadInstances(AllDeadInstances);
		}

		if (bStandInForReferencedDeadClasses)
		{
			DeadClasses.Reset();
			GatherDeadClasses(DeadClasses);
			bool bNeedsReinstancing = false;
			for (UVerseClass* DeadClass : DeadClasses)
			{
				// A class at the path already, live or a stand-in, took what the build or an earlier sweep could reach. A class
				// with instances is dealt with below; an instance already marked garbage, destroyed but still held somewhere,
				// is not one.
				const FTopLevelAssetPath DeadClassPath = DeadClass->GetReinstancedClassPathName();
				TArray<UObject*> Instances;
				GetObjectsOfClass(DeadClass, Instances, /*bIncludeDerivedClasses*/ false, RF_ClassDefaultObject, EInternalObjectFlags::Garbage);
				if (IsValid(DeadClass) && DeadClassPath.IsValid() && FindObject<UVerseClass>(DeadClassPath) == nullptr && Instances.IsEmpty())
				{
					if (UVerseClass* Placeholder = FindOrCreatePlaceholderForDeadClass(DeadClass, DeadClassPath))
					{
						Runtime->EnqueueReinstancingTask(DeadClass, Placeholder);
						bNeedsReinstancing = true;
					}
				}
			}
			if (bNeedsReinstancing)
			{
				Runtime->ProcessReinstancingQueue();
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
				AllDeadInstances.Reset();
				GatherAllDeadInstances(AllDeadInstances);
			}
		}

		// Any dead class instances left at this point?
		if (AllDeadInstances.Num())
		{
			TSet<UObject*> DeadInstances;
			TSet<UObject*> DeadTemplateInstances;
			TSet<UObject*> NecroticObjects;

			// While GatherAllDeadInstances collects all instances, we now want only those to which references can actually be nulled 
			ParseDeadInstances(AllDeadInstances, DeadInstances, NecroticObjects, DeadTemplateInstances);



			TSet<UVerseClass*> DeadClassesWithActiveInstances;
			GetObjectVerseClasses(DeadInstances, DeadClassesWithActiveInstances);

			if (DeadClassesWithActiveInstances.Num() > 0)
			{
				// In this case, if property bag features are enabled, we attempt to create a placeholder type so we can instance it as a property bag in order to preserve any dead class instance data.
				if (UE::FPropertyBagRepository::IsPropertyBagPlaceholderObjectFeatureEnabled(UE::FPropertyBagRepository::EPlaceholderObjectFeature::ReplaceDeadClassInstanceTypes))
				{
					bool bNeedsReinstancing = false;
					for (UVerseClass* DeadClass : DeadClassesWithActiveInstances)
					{
						UVerseClass* ReplacementClass = nullptr;
						FTopLevelAssetPath DeadClassPath = DeadClass->GetReinstancedClassPathName();
						if (DeadClassPath.IsValid())
						{
							// A live class at the dead class's original path means the class was regenerated rather than deleted, so
							// its remaining instances are moved to that class. Placeholders are only for classes that no longer exist.
							UVerseClass* ExistingClass = FindObject<UVerseClass>(DeadClassPath);
							if (IsValid(ExistingClass)
								&& !ExistingClass->HasAnyClassFlags(CLASS_NewerVersionExists)
								&& !UE::FPropertyBagRepository::IsPropertyBagPlaceholderType(ExistingClass))
							{
								ReplacementClass = ExistingClass;
							}
							else
							{
								// Restrict placeholder types to dead content package types with active instances (ignore VNI package types, etc.).
								ReplacementClass = FindOrCreatePlaceholderForDeadClass(DeadClass, DeadClassPath);
							}
						}

						if (ReplacementClass)
						{
							Runtime->EnqueueReinstancingTask(DeadClass, ReplacementClass);
							bNeedsReinstancing = true;
						}
					}

					if (bNeedsReinstancing)
					{
						// The reinstancer will handle the creation of property bag instances using the placeholder type(s).
						Runtime->ProcessReinstancingQueue();

						// Run a GC pass to clean up any dead class objects that were successfully replaced by a placeholder type.
						CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

						// Rebuild the set of dead class instances after reinstancing. If any dead classes remain, we'll alert the user.
						AllDeadInstances.Reset();
						DeadInstances.Reset();
						NecroticObjects.Reset();
						DeadTemplateInstances.Reset();
						DeadClassesWithActiveInstances.Reset();
						GatherAllDeadInstances(AllDeadInstances);
						if (AllDeadInstances.Num() > 0)
						{
							ParseDeadInstances(AllDeadInstances, DeadInstances, NecroticObjects, DeadTemplateInstances);
							GetObjectVerseClasses(DeadInstances, DeadClassesWithActiveInstances);
						}
					}
				}


			}
			
			TSet<UVerseClass*> DeadClassesWithActiveTemplateInstances;
			GetObjectVerseClasses(DeadTemplateInstances, DeadClassesWithActiveTemplateInstances);

			const TSet<UVerseClass*> ActiveInstanceUnion = DeadClassesWithActiveInstances.Union(DeadClassesWithActiveTemplateInstances);
			const TSet<UObject*> AffectedInstanceUnion = DeadInstances.Union(NecroticObjects);
			if (ActiveInstanceUnion.Num() > 0 || AffectedInstanceUnion.Num() > 0)
			{
				const bool bAllowUserPrompts = !ISolarisEditorModule::IsUnattended(LastBuildScriptsInstigator);
				auto DidUserWantToRebuild = [this, &Runtime, bAllowUserPrompts](const TSet<UVerseClass*>& ActiveDeadClasses, const TSet<UObject*>& AffectedInstances)
					{
						// No one is present to answer this modal in an unattended session or a scripted build, so skip it.
						if (bAllowUserPrompts && !UE::IsRunningUnattendedScript() && !FApp::IsUnattended() && DoesUserWantToRebuild(ActiveDeadClasses, AffectedInstances))
						{
							// Let Solaris Runtime know we found dead classes with active instances so that it 
							// can look them up when creating new classes and pass them to the reinstancer
							for (UVerseClass* ActiveDeadClass : ActiveDeadClasses)
							{
								// Property chains of dead classes can get corrupted during reinstancing
								// (e.g. when the superstruct gets reinstanced but not the dead class itself, then the property ref chain is left dangling)
								// so re-link just to be sure
								ActiveDeadClass->StaticLink(true);
								Runtime->AddActiveDeadClass(ActiveDeadClass);
							}
							return true;
						}

						return false;
					};

				if (DidUserWantToRebuild(ActiveInstanceUnion, AffectedInstanceUnion))
				{
					return true;
				}
			}

			TSet<UVerseClass*> AllDeadClassesWithActiveInstances;
			GetObjectVerseClasses(AllDeadInstances, AllDeadClassesWithActiveInstances);
			RemoveReferencesToOutdatedClasses(AllDeadClassesWithActiveInstances, DeadInstances, DeadTemplateInstances);
			bRemoveReferencesToOutdatedClassesCalled = true;
		}
	}

	if (!bRemoveReferencesToOutdatedClassesCalled)
	{
		// Broadcast empty dead references removed so that any subsystem not covered by this logic can do a cleanup if it wants to.
		RemoveReferencesToOutdatedClasses({}, {}, {});
		bRemoveReferencesToOutdatedClassesCalled = true;
	}

	// If we got here then there's either no (more) dead class instances or the user decided to ignore the warnings and wipe out references to them
	// In either case clear the cache of previously found active dead classes
	Runtime->ClearActiveDeadClasses();

	return false;
}


bool FSolarisEditorModule::DoesUserWantToRebuild(const TSet<UVerseClass*>& ActiveDeadClasses, const TSet<UObject*>& AffectedInstances) const
{
	// Configure buttons shown dynamically as specified by CVar Settings
	TArray<SCustomDialog::FButton> DynamicButtons;
	DynamicButtons.Reserve(2);
	DynamicButtons.Emplace(SCustomDialog::FButton(LOCTEXT("VerseDeadInstancesCheck.Rebuild", "Rebuild")).SetPrimary(true));
	DynamicButtons.Emplace(SCustomDialog::FButton(LOCTEXT("VerseDeadInstancesCheck.Continue", "Continue")));

	TStringBuilder<256> DeadClassList;
	int i = 0;
	for (UVerseClass* DeadClass : ActiveDeadClasses)
	{
		DeadClassList.Appendf(TEXT("[%d]: "), ++i);
		DeadClassList += FPaths::GetExtension(DeadClass->PreviousPathName);
		DeadClassList += TEXT("\n");
	}

	TStringBuilder<1024> AffectedInstanceList;
	i = 0;
	for (UObject* AffectedInstance : AffectedInstances)
	{
		AffectedInstanceList.Appendf(TEXT("[%d]: "), ++i);
		const UWorld* MaybeWorld = AffectedInstance->GetWorld();
		const UObject* MaybePersistentLevel = MaybeWorld ? MaybeWorld->PersistentLevel.Get() : nullptr;
		AffectedInstanceList += AffectedInstance->GetPathName(MaybePersistentLevel);
		AffectedInstanceList += TEXT("\n");
	}

	const FText ErrorMsg = FText::Format(LOCTEXT("VerseDeadInstancesCheck.ErrorMessage",
			"This level contains objects that refer to these missing Verse classes:\n\n{1}\n\n"\

			"These classes may have been renamed, moved, or deleted. If this is not intentional undo those changes in VSCode and rebuild.\n\n"\

			"If you continue, these objects will no longer work as before:\n\n{2}\n\n"\

			"Saving the level in this state will mutate the objects, and you might need to fix them up them manually."),
			FText::AsNumber(ActiveDeadClasses.Num()), FText::FromString(DeadClassList.ToString()), FText::FromString(AffectedInstanceList.ToString()));

	// Pause Auto-Save while we are waiting on user to fix OR continue past validation errors
	if (GUnrealEd)
	{
		GUnrealEd->GetPackageAutoSaver().SuspendAutoSave();
	}

	// Customized version of SMessageDialog
	const TSharedRef<SCustomDialog> Dialog = SNew(SCustomDialog)
		.Title(LOCTEXT("VerseDeadInstancesCheck.Title", "Verse Validation Errors"))
		.ClientSize(FVector2D(800.f, 300.f))
		.Content()
		[
			SNew(SScrollBox)
			.Orientation(Orient_Horizontal)
			+ SScrollBox::Slot()
			[
				SNew(SVerticalBox)

				// error message
				+ SVerticalBox::Slot()
				.AutoHeight()
				.HAlign(HAlign_Left)
				[
					SNew(STextBlock)
					.Text(FText::Format(LOCTEXT("VerseDeadInstancesCheck.Classes",
						"This level contains objects that refer to these missing Verse classes:\n"), FText::AsNumber(ActiveDeadClasses.Num())))
				]

				// Dead Class List
				+ SVerticalBox::Slot()
				.AutoHeight()
				.HAlign(HAlign_Fill)
				[
					SNew(SBox)
					.MaxDesiredHeight(150.f)
					[
						SNew(STextBlock)
						.Text(FText::FromString(DeadClassList.ToString()))
					]
				]

				// error message
				+ SVerticalBox::Slot()
				.AutoHeight()
				.HAlign(HAlign_Left)
				[
					SNew(STextBlock)
					.Text(LOCTEXT("VerseDeadInstancesCheck.AffectedInstances",
						"These classes may have been renamed, moved, or deleted. If this is not intentional undo those changes in VSCode and rebuild.\n\n"\
						"If you continue, these objects will no longer work as before:\n"
					))
				]

				// Affected Instance List
				+ SVerticalBox::Slot()
				.AutoHeight()
				.HAlign(HAlign_Fill)
				[
					SNew(SBox)
					.MaxDesiredHeight(150.f)
					[
						SNew(STextBlock)
						.Text(FText::FromString(AffectedInstanceList.ToString()))
					]
				]

				// error message
				+ SVerticalBox::Slot()
				.AutoHeight()
				.HAlign(HAlign_Left)
				[
					SNew(STextBlock)
					.Text(LOCTEXT("VerseDeadInstancesCheck.Warning",
						"Saving the level in this state will mutate the objects, and you might need to fix them up them manually."))
				]
			]
		]
		.WindowArguments(SWindow::FArguments()
			.IsTopmostWindow(true)
			.SizingRule(ESizingRule::UserSized)
			.HasCloseButton(false))
		.RootPadding(16.f)
		.Buttons(DynamicButtons)
		.Icon(FAppStyle::Get().GetBrush("Icons.WarningWithColor.Large"))
		.HAlignContent(HAlign_Fill)
		.VAlignContent(VAlign_Fill)
		.IconDesiredSizeOverride(FVector2D(24.f, 24.f))
		.HAlignIcon(HAlign_Left)
		.VAlignIcon(VAlign_Top)
		.ContentAreaPadding(FMargin(16.f, 0.f, 0.f, 0.f))
		.UseScrollBox(true)
		.ButtonAreaPadding(FMargin(0.f, 32.f, 0.f, 0.f))
		.BeforeButtons()
		[
			SNew(SHorizontalBox)

			// Copy Message hyperlink
			+ SHorizontalBox::Slot()
				.AutoWidth()
				.HAlign(HAlign_Left)
				.VAlign(VAlign_Center)
				[
					SNew(SButton)
						.ButtonStyle(FAppStyle::Get(), "SimpleButton")
						.OnClicked_Lambda([ErrorMsg](){
							FPlatformApplicationMisc::ClipboardCopy(*ErrorMsg.ToString());
							return FReply::Handled();
						})
						.ToolTipText(LOCTEXT("VerseDeadInstancesCheck.CopyMessageTooltip", "Copy the text in this message to the clipboard (CTRL+C)"))
						.ContentPadding(2.f)
						.Content()
						[
							SNew(SImage)
							.Image(FAppStyle::Get().GetBrush("Icons.Clipboard"))
							.ColorAndOpacity(FSlateColor::UseForeground())
						]
				]

			// Open VSCode button
			+ SHorizontalBox::Slot()
				.AutoWidth()
				.HAlign(HAlign_Left)
				.VAlign(VAlign_Center)
				.Padding(FMargin(16.f, 0.f, 0.f, 0.f))
				[
					SNew(SButton)
					.OnClicked(FOnClicked::CreateLambda([]() {
							ISolarisEditorModule::Get().OpenCurrentVSCodeWorkspace();
							return FReply::Handled();
						}))
					.Text(LOCTEXT("VerseDeadInstancesCheck.OpenVSCode", "Open VS Code"))
					.ToolTipText(LOCTEXT("VerseDeadInstancesCheck.OpenVSCodeTooltip", "Open the current project's workspace in VS	Code."))
				]
		]
		.OnClosed_Lambda([]() {
				if (GUnrealEd)
				{
					GUnrealEd->GetPackageAutoSaver().ResumeAutoSave();
				}
			});

	return Dialog->ShowModal() == 0;
}

void FSolarisEditorModule::RemoveReferencesToOutdatedClasses(const TSet<UVerseClass*>& DeadClasses, const TSet<UObject*>& DeadInstances, const TSet<UObject*>& DeadTemplateInstances)
{
	using namespace SolarisEditorPrivate;

	// Let everyone know we're about to remove some references
	FCoreUObjectDelegates::OnVerseDeadObjectReferences.Broadcast(reinterpret_cast<const TSet<UClass*>&>(DeadClasses), DeadInstances, DeadTemplateInstances);

	// If the user decided to not take action, eliminate references to instances of dead classes
	FDeadReferenceProcessor DeadInstanceEliminator(DeadInstances, EDeadReferenceProcessorMode::EliminateReferences);
	DeadInstanceEliminator.Run();

	// Mark object that had references to stale instances removed as dirty so that the editor prompts the user
	// to save packages
	for (UObject* Object : DeadInstanceEliminator.GetModifiedObjects())
	{
		Object->Modify();
	}

	TSet<UObject*>& NulledDeadClassInstances = DeadInstanceEliminator.GetDeadInstances();
	if (NulledDeadClassInstances.Num() > 0)
	{
		FMessageLog VerseBuildLog("VerseBuild");

		// Log a warning for each instance of outdated classes
		for (UObject* Object : NulledDeadClassInstances)
		{
			UVerseClass* DeadClass = CastChecked<UVerseClass>(Object->GetClass());
			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("Object"), FText::FromString(Object->GetPathName()));
			Arguments.Add(TEXT("Class"), FText::FromString(DeadClass->PreviousPathName));
			VerseBuildLog.Warning()
				->AddToken(FTextToken::Create(FText::Format(LOCTEXT("StaleClassCheck_Message_StaleInstance", "'{Object}' is an instance of a stale class {Class} that no longer exists. This instance will not work until class is redefined and map is re-loaded."), Arguments)));
		}

		VerseBuildLog.Open(EMessageSeverity::Warning);
	}
}

void FSolarisEditorModule::OnScriptBuildStarted(const TSharedRef<FSolBuildResults>& /*BuildResults*/)
{
	SolarisEditor->CurrentBuildScriptsIcon = &SolarisEditor->BuildScriptsLoadingIcon;
	SolBuildNotifications::GetDiagnosticMessageLog()->ClearMessages();
	ClearBuildErrorNotification();
	SolarisEditor->BuildDiagnostics.Empty();
	SolarisEditor->AssetsDigestDiagnostics.Empty();
}

void FSolarisEditorModule::OnScriptDiagnostic(const TSharedRef<FSolBuildResults>& /*BuildResults*/, const FSolDiagnostic& Diagnostic)
{
	SolBuildNotifications::LogDiagnosticMessage(Diagnostic);
	SolarisEditor->BuildDiagnostics.Add(Diagnostic);
}

void FSolarisEditorModule::OnAssetsDigestDiagnostic(const TSharedRef<FSolBuildResults>& /*BuildResults*/, const FSolDiagnostic& Diagnostic)
{
	// It's possible to have compilation errors in the digest right now. For example when using verse reserved words as the name of an asset
	// If the user code compilation already threw this error then we don't need to throw it again when trying to generate the digest.
	if (!SolarisEditor->BuildDiagnostics.Contains(Diagnostic))
	{
		SolBuildNotifications::LogDiagnosticMessage(Diagnostic);
	}

	SolarisEditor->AssetsDigestDiagnostics.Add(Diagnostic);
}

void FSolarisEditorModule::OnScriptBuildComplete(const TSharedRef<FSolBuildResults>& BuildResults)
{
	// NOTE: (yiliang.siew) We exit early here because if the plugin is being duplicated, we don't want to trigger
	// overwriting the VS Code workspace/`.vproject` file with the wrong temporary project that's created during duplication.
	if (ISolarisModule::Get().IsDuplicatingPlugin())
	{
		return;
	}
	const ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	if (!CompilerModule.IsBuildingAllowed() || !ensure(SolarisEditor))
	{
		return;
	}

	// Whenever a build is done, regardless of outcome, we reset this flag
	SolarisEditor->bReflectedAssetsMightHaveChangedSinceLastBuild = false;

	IVerseWorkflowServerModule& VerseWorkflowServerModule = IVerseWorkflowServerModule::Get();

	const bool bBuildHasErrors = BuildResults->HasBuildFailures();
	const bool bBuildAssetsDigestHasErrors = BuildResults->HasBuildAssetsDigestFailures();

	if (BuildResults->BuildRequestType == ESolBuildRequestType::Build && BuildResults->bSuccess && !bBuildHasErrors && !bBuildAssetsDigestHasErrors)
	{
		SolarisEditor->ReleaseRemovedVersePackages();
	}

	if ( bBuildHasErrors || bBuildAssetsDigestHasErrors )
	{
		ShowBuildErrorNotification();
		SolarisEditor->CurrentBuildScriptsIcon = &SolarisEditor->BuildScriptsErrorIcon;

		// Disable Auto-Save on failure, only reenable after a successful build
		if (!SolarisEditor->SuspendAutoSaveGuard)
		{
			SolarisEditor->SuspendAutoSaveGuard = MakeUnique<FPackageAutoSaverScopeGuard>();
		}

		if (SolarisEditor->bShowAutoSaveDisabledNotification)
		{
			FNotificationInfo Info(LOCTEXT("AutosaveDisabled", "Autosave disabled due to Verse build errors"));
			FAppStyle::GetBrush(TEXT("MessageLog.Warning"));
			Info.ExpireDuration = 5.0;
			FSlateNotificationManager::Get().AddNotification(Info);
			UE_LOGF(LogSolarisEditor, Warning, "Autosave disabled until no Verse build errors are detected!");
			SolarisEditor->bShowAutoSaveDisabledNotification = false;
		}

		if (bBuildAssetsDigestHasErrors)
		{
			SolBuildNotifications::LogBuildMessage(LOCTEXT("AssetsDigestFailure", "The assets digest could not be generated. Please fix any compile errors and ensure that your imported assets do not have names that clash with existing Verse symbols."), EMessageSeverity::Error);
		}
		
		VerseWorkflowServerModule.UpdateBuildState(VerseWorkflowProtocol::EBuildState::Errors);
	}
	else if (BuildResults->HasBuildWarnings())
	{
		SolarisEditor->CurrentBuildScriptsIcon = &SolarisEditor->BuildScriptsWarningIcon;
		VerseWorkflowServerModule.UpdateBuildState(VerseWorkflowProtocol::EBuildState::Warnings);
	}
	else
	{
		// Re-enable autosave if we have disabled it due to script errors
		if (SolarisEditor->SuspendAutoSaveGuard)
		{
			SolarisEditor->SuspendAutoSaveGuard.Reset();
			SolarisEditor->bShowAutoSaveDisabledNotification = true;
		}

		SolBuildNotifications::LogBuildMessage(LOCTEXT("CompileComplete", "Compilation complete."), EMessageSeverity::Info);
		SolarisEditor->CurrentBuildScriptsIcon = &SolarisEditor->BuildScriptsSuccessIcon;

		if (BuildResults->Runtime && !BuildResults->Runtime->IsFullyLinked())
		{
			TArray<FSolDiagnostic> PendingLinkTasks;
			BuildResults->Runtime->GetLinkStatus(PendingLinkTasks);

			SolBuildNotifications::LogBuildMessage(FText::Format(LOCTEXT("LinkIncomplete", "CAUTION: Script linking incomplete. {0} unresolved link tasks (NOTE: They may be resolved at runtime):"), PendingLinkTasks.Num()), 
				EMessageSeverity::Info);

			for (FSolDiagnostic& LinkDiagnostic : PendingLinkTasks)
			{
				// Cannot warn/error on these, as those warnings and errors get picked up during cook.
				// It is reasonable for a dynamic-link task to be pending, as a C++ module could not be loaded yet (deferred until PIE, etc.).
				LinkDiagnostic.Info.Severity = ELogVerbosity::Display;
				SolBuildNotifications::LogDiagnosticMessage(LinkDiagnostic);
			}
		}
		else
		{
			SolBuildNotifications::LogBuildMessage(LOCTEXT("LinkComplete", "Linking complete."), EMessageSeverity::Info);
			SolBuildNotifications::LogBuildMessage(LOCTEXT("BuildComplete", "SUCCESS -- Build complete."), EMessageSeverity::Info);

			// All went well - if we are cooking a plugin, load the assets for it
			FString DLCPluginName;
			const bool bHaveDLCPluginName = FParse::Value(FCommandLine::Get(), TEXT("DLCNAME="), DLCPluginName);
			if (bHaveDLCPluginName && IsRunningCommandlet())
			{
				const TArray<FName> UsedAssetDependencies = CompilerModule.GetUsedAssetDependencies(FName{DLCPluginName});
				if (!UsedAssetDependencies.IsEmpty())
				{
					// Manually load all assets that are referenced by Verse code since they might not be referenced elsewhere
					UE_LOGF(LogSolarisEditor, Display, "Loading %d Verse dependency assets for plugin '%ls' into memory.", UsedAssetDependencies.Num(), *DLCPluginName);
					for (const FName& AssetPath : UsedAssetDependencies)
					{
						const FString PackageName = FPackageName::ObjectPathToPackageName(AssetPath.ToString());
						LoadPackageAsync(PackageName, FLoadPackageAsyncDelegate::CreateLambda(
							[AssetPath, PackageName] AUTORTFM_ENABLE (const FName& LoadedPackageName, UPackage* LoadedPackage, EAsyncLoadingResult::Type Result)
							{
								UE_LOGF(LogSolarisEditor, Display, "Loaded Verse dependency asset '%ls': %ls", *PackageName, Result == EAsyncLoadingResult::Succeeded ? TEXT("SUCCESS") : TEXT("FAILURE"));
							}));
					}
				}
			}
		}
		VerseWorkflowServerModule.UpdateBuildState(VerseWorkflowProtocol::EBuildState::Success);
	}

	// After recompile, mark generated project files stale
	bGeneratedProjectFilesStale = true;

	// NOTE: (yiliang.siew) For now, we must still re-generate the project files at this point because Visual Verse relies on the `.vproject` file 
	// in order to even display a file hierarchy (since it compiles the VST to do so). We cannot just rely on only generating these project files 
	// on-demand when editing a `.verse` file is requested.
	// Check `IsRunningCookCommandlet` specifically rather than something like `FApp::IsUnattended`. While amalgamated digests are ordinarily only
	// used by the editor, there are automation scenarios that generate them for testing purposes.
	if (!IsRunningCookCommandlet())
	{
		bGeneratedProjectFilesStale = !SolarisEditor->GenerateProjectFiles(BuildResults->AssetDigestIde);
	}

	// Since we have re-instanced old classes and possibly created new classes, ask the class viewer module to repopulate its cache
	SClassViewer::RequestPopulateClassHierarchy();
}

// TODO: review this method, as it is a copy of OnScriptBuildComplete and probably we don't need to do as much, or at least we should aim at centralizing some code
void FSolarisEditorModule::OnAssetDigestBuildComplete(const TSharedRef<FSolBuildResults>& BuildResults, const TSharedPtr<ISolIdeSourceProject>& Project)
{
	// NOTE: (yiliang.siew) We exit early here because if the plugin is being duplicated, we don't want to trigger
	// overwriting the VS Code workspace/`.vproject` file with the wrong temporary project that's created during duplication.
	if (ISolarisModule::Get().IsDuplicatingPlugin())
	{
		return;
	}
	const ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	if (!CompilerModule.IsBuildingAllowed() || !ensure(SolarisEditor))
	{
		return;
	}

	// Whenever a build is done, regardless of outcome, we reset this flag
	SolarisEditor->bReflectedAssetsMightHaveChangedSinceLastBuild = false;

	const bool bBuildHasErrors = BuildResults->HasBuildFailures();
	const bool bBuildAssetsDigestHasErrors = BuildResults->HasBuildAssetsDigestFailures();

	if (bBuildHasErrors || bBuildAssetsDigestHasErrors)
	{
		ShowBuildErrorNotification();

		if (bBuildAssetsDigestHasErrors)
		{
			SolBuildNotifications::LogBuildMessage(LOCTEXT("AssetsDigestFailure", "The assets digest could not be generated. Please fix any compile errors and ensure that your imported assets do not have names that clash with existing Verse symbols."), EMessageSeverity::Error);
		}
	}
	else if (!BuildResults->bSuccess)
	{
		// Digest-only builds do not report their compile errors; see FSolBuildResults::HandleBuildAssetsDiagnostic.
		SolBuildNotifications::LogBuildMessage(LOCTEXT("AssetsDigestIncomplete", "The assets digest could not be generated and will be regenerated by the next successful build."), EMessageSeverity::Info);
	}
	else
	{
		SolBuildNotifications::LogBuildMessage(LOCTEXT("AssetDigestGenerationComplete", "Assets Digest generation complete."), EMessageSeverity::Info);
	}

	if (Project.IsValid())
	{
		uLang::DigestUtils::EDigestWriteFlags WriteFlags = uLang::DigestUtils::EDigestWriteFlags::WriteDigests
			| uLang::DigestUtils::EDigestWriteFlags::OnlyUserAssetDigests;
		ensureMsgf(SolarisEditor->SerializeSourceProject(Project.ToSharedRef(), WriteFlags, FULangConversionUtils::FStringToULangStr(SolarisEditor->CurrentProjectInfo.VersePath), BuildResults->AssetDigestIde), TEXT("Failed to write out source project %s!"), *Project->GetProjectName());
	}
}

void FSolarisEditorModule::OnOpenWithVSCodeRequested(const FString& InFilePath, const int32 InLine, const int32 InCharacter)
{
	EditVerseFile(InFilePath, InLine, InCharacter);
}

void FSolarisEditorModule::OnChangelistFileDoubleClicked(const FString& InFilePath)
{
	if (FPaths::GetExtension(InFilePath).Equals(TEXT("verse"), ESearchCase::IgnoreCase))
	{
		EditVerseFile(InFilePath);
	}
}

TArray<FSolDiagnostic> FSolarisEditorModule::OnForceLink()
{
	ISolarisLoadCompilerModule& CompilerModule = ISolarisLoadCompilerModule::Get();
	TSharedPtr<ISolarisRuntime> Runtime = CompilerModule.GetWorkingRuntime();

	TArray<FSolDiagnostic> ForceLinkDiagnostics;
	if (Runtime)
	{
		SolBuildNotifications::LogBuildMessage(LOCTEXT("ForceLinking", "Forcing link process (WARNING: This may result in incomplete classes and erroneous bytecode)."), EMessageSeverity::Warning);
		Runtime->ForceLinking(ForceLinkDiagnostics);
	}

	for (const FSolDiagnostic& Diagnostic : ForceLinkDiagnostics)
	{
		SolBuildNotifications::LogDiagnosticMessage(Diagnostic);
	}

	if (ForceLinkDiagnostics.Num() > 0)
	{
		ShowBuildErrorNotification();
		SolBuildNotifications::LogBuildMessage(
			FText::Format(LOCTEXT("ForceLinkFailure", "Force-Link process completed with {0} error(s)."), ForceLinkDiagnostics.Num()),
			EMessageSeverity::Error
			);
	}
	else
	{
		SolBuildNotifications::LogBuildMessage(LOCTEXT("ForceLinkSuccess", "SUCCESS -- Force linking completed without issue."), EMessageSeverity::Info);
	}
	return ForceLinkDiagnostics;
}

void FSolarisEditorModule::ShowBuildErrorNotification()
{
	ClearBuildErrorNotification();

	SolarisEditor->BindRebuildDelegate();
	SolarisEditor->ActiveErrNotification = SolBuildNotifications::ShowBuildErrorNotification(SolarisEditor->RebuildDelegate);
}

void FSolarisEditorModule::ClearBuildErrorNotification()
{
	if (SolarisEditor->ActiveErrNotification.IsValid())
	{
		TSharedPtr<SNotificationItem> OldNotification = SolarisEditor->ActiveErrNotification.Pin();
		OldNotification->SetEnabled(false);
		OldNotification->SetCompletionState(SNotificationItem::CS_Success);
		OldNotification->ExpireAndFadeout();
		SolarisEditor->ActiveErrNotification.Reset();
	}
}

void FSolarisEditor::OnPropertyChanged(UObject* ObjectBeingModified, FPropertyChangedEvent& PropertyChangedEvent)
{
	if (ObjectBeingModified && PropertyChangedEvent.ChangeType & EPropertyChangeType::ArrayAdd)
	{
		if (FArrayProperty* ArrayProperty = CastField<FArrayProperty>(PropertyChangedEvent.MemberProperty))
		{
			if (FStructProperty* InnerStructProperty = CastField<FStructProperty>(ArrayProperty->Inner))
			{
				if (UVerseStruct* VerseStruct = Cast<UVerseStruct>(InnerStructProperty->Struct))
				{
					const void* ArrayAddress = reinterpret_cast<const char*>(ObjectBeingModified) + ArrayProperty->GetOffset_ForInternal();
					FScriptArrayHelper ArrayHelper(ArrayProperty, ArrayAddress);
					const int32 ArrayIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.MemberProperty);
					if (ArrayIndex != -1)
					{
						Verse::FInstantiationScope InstantiationScope({.Outer = ObjectBeingModified, .Flags = ObjectBeingModified->GetMaskedFlags(RF_PropagateToSubObjects)});
						VerseStruct->InvokeDefaultFactoryFunction(ArrayHelper.GetRawPtr(ArrayIndex));
					}
				}
			}
		}
	}
}

TStatId FSolarisEditor::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(FSolarisEditor, STATGROUP_Tickables);
}

void FSolarisEditor::Tick(float DeltaTime)
{
	if (bReflectedAssetsMightHaveChangedSinceLastBuild &&
		ISolarisLoadCompilerModule::IsLoaded() &&
		ISolarisLoadCompilerModule::Get().IsBuildingAllowed())
	{
		bReflectedAssetsMightHaveChangedSinceLastBuild = false;
		// For now, only trigger a build while a project is open
		if (!CurrentProjectInfo.Name.IsEmpty() && bVerseAssetDigestAutoUpdateEnabled)
		{
			ISolarisEditorModule::Get().BuildAssetsDigest();
		}
	}

	TimeElapsedSinceLastFileEvent += DeltaTime;
	if (TimeElapsedSinceLastFileEvent > FileEventProcessingIntervalInSeconds)
	{
		// Coalesce file events here. For now, we're only handling the case where a file is removed and then added again immediately, or vice versa.
		// In the future, if file modified events are supported, this should coalesce them as well.
		TMap<FName, int32> CoalescedChanges;
		CoalescedChanges.Reserve(VerseFileEventsQueue.Num());
		for (const FVerseFileEvent& Event : VerseFileEventsQueue)
		{
			int32 EventValue = 0;
			if (int32* CurrentValue = CoalescedChanges.Find(Event.FileName))
			{
				EventValue = *CurrentValue;
			}
			if (Event.EventType == EVerseFileAction::Removed)
			{
				CoalescedChanges.Add(Event.FileName, EventValue - 1);
			}
			else if (Event.EventType == EVerseFileAction::Added)
			{
				CoalescedChanges.Add(Event.FileName, EventValue + 1);
			}
			else
			{
				// Unhandled event type should be an error.
				checkf(false, TEXT("Unhandled event type when coalescing Verse file event changes!"));
			}
		}

		IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
		ISolarisModule& SolarisModule = ISolarisModule::Get();
		TSharedRef<ISolarisRuntime> SolarisRuntime = SolarisModule.GetRuntime();

		// Now go through the changes and fire off builds as needed.
		for (const auto& Change : CoalescedChanges)
		{
			if (Change.Value != 0)
			{
				// Force invalidation of all the cached Verse packages, because we need the Verse packages list to be properly
				// refreshed since adding/removing a `.verse` file could be the first/last file in the project, thus resulting
				// in a new package being created/destroyed.
				InvalidateCachedAllVersePackages();

				// Also update the Visual Verse UI if the asset registry is done with the initial scan
				if (GEditor)
				{
					if (VersaTilesIde.IsValid() && !AssetRegistry.IsLoadingAssets())
					{
						VersaTilesIde.Pin()->RegenerateSourceFileProject("");
					}
				}
				break;
			}
		}

		VerseFileEventsQueue.Empty();
		TimeElapsedSinceLastFileEvent = 0.0f;
	}
}

void FSolarisEditor::OnAssetFilesLoaded()
{
	// Register these expensive callbacks only once all initial assets have loaded, so we catch only incremental asset changes
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::Get().LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	OnAssetAddedHandle = AssetRegistryModule.Get().OnAssetAdded().AddRaw(this, &FSolarisEditor::OnAssetAdded);
	OnAssetRemovedHandle = AssetRegistryModule.Get().OnAssetRemoved().AddRaw(this, &FSolarisEditor::OnAssetRemoved);
	OnAssetRenamedHandle = AssetRegistryModule.Get().OnAssetRenamed().AddRaw(this, &FSolarisEditor::OnAssetRenamed);
	// Then unregister this callback since we don't want this code to run twice
	AssetRegistryModule.Get().OnFilesLoaded().Remove(OnFilesLoadedHandle);
	OnFilesLoadedHandle.Reset();
}

void FSolarisEditor::OnAssetAdded(const struct FAssetData& AssetData)
{
	TStringBuilder<FName::StringBufferSize> Builder;
	AssetData.AppendObjectPath(Builder);
	OnAssetChange(AssetData, Builder);
}

void FSolarisEditor::OnAssetRemoved(const struct FAssetData& AssetData)
{
	TStringBuilder<FName::StringBufferSize> Builder;
	AssetData.AppendObjectPath(Builder);
	OnAssetChange(AssetData, Builder);
}

void FSolarisEditor::OnAssetRenamed(const struct FAssetData& AssetData, const FString& OldObjectPath)
{
	OnAssetChange(AssetData, OldObjectPath);
	TStringBuilder<FName::StringBufferSize> Builder;
	AssetData.AppendObjectPath(Builder);
	OnAssetChange(AssetData, Builder);
}

bool FSolarisEditor::IsRelevantAsset(const struct FAssetData& AssetData, FStringView ObjectPath) const
{
	if (AssetData.HasAnyPackageFlags(PKG_ContainsMapData|PKG_ContainsMap))
	{
		return false;
	}

	// For now, only handle this callback while a project is open
	if (CurrentProjectInfo.Name.IsEmpty())
	{
		return false;
	}

	const bool bValidPath = ObjectPath.Len() > CurrentProjectInfo.Name.Len() + 2
		&& ObjectPath[0] == '/'
		&& ObjectPath[CurrentProjectInfo.Name.Len() + 1] == '/'
		&& ObjectPath.Mid(1, CurrentProjectInfo.Name.Len()) == CurrentProjectInfo.Name;

	return bValidPath;
}

void FSolarisEditor::OnAssetChange(const FAssetData& AssetData, FStringView ObjectPath)
{
	bReflectedAssetsMightHaveChangedSinceLastBuild |= IsRelevantAsset(AssetData, ObjectPath);
}

void ISolarisEditorModule::UpdateVisualVerseProjectContentPath(const FString& VerseContentPath, const FString& ProjectName)
{
	UpdateVerseIde(ProjectName, { FULangConversionUtils::FStringToULangStr(VerseContentPath) });
}

#undef LOCTEXT_NAMESPACE
IMPLEMENT_MODULE(FSolarisEditorModule, SolarisEditor);

#if PLATFORM_WINDOWS
#include "Windows/HideWindowsPlatformTypes.h"
#endif
