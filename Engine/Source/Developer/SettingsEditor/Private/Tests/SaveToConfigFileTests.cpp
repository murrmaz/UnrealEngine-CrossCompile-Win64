// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Blueprint/ScriptExceptionCapture.h"
#include "Framework/Docking/TabManager.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/NamePermissionList.h"
#include "Misc/Paths.h"
#include "SaveToConfigFileTestSettings.h"
#include "SettingsScriptingSubsystem.h"
#include "Tests/FakeSourceControlProvider.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

BEGIN_DEFINE_SPEC(FSaveToConfigFileSpec, "Editor.SettingsEditor.SettingsSubsystem.SaveToConfigFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	// SaveToConfigFile keeps no state, so the tests call their own instance rather than the editor's.
	TStrongObjectPtr<USettingsScriptingSubsystem> Subsystem;
	USaveToConfigFileTestDefaultSettings* Settings = nullptr;

	// Absolute path of Settings' Default<Config>.ini.
	FString DefaultConfigFile;

	// Owns the tab deny-list entry that hides Project Settings.
	FName TabPermissionOwner = FName("FSaveToConfigFileSpec");

	static constexpr const TCHAR* OriginalContents = TEXT("[OtherSection]\r\nOtherKey=OtherValue\r\n");

	// Calls SaveToConfigFile from a script frame, so that its errors raise. OutRaised gets the raised messages.
	FString Save(UObject* Object, EConfigFileReadOnlyAction ReadOnlyAction, FString& OutRaised)
	{
		USettingsScriptingSubsystem* Target = Subsystem.Get();
		if (Target == nullptr)
		{
			AddError(TEXT("No SettingsScriptingSubsystem"));
			return FString();
		}

		FString Result;
		FScopedScriptExceptionCapture Capture;
		FScopedScriptExceptionCapture::CallWithinScriptContext([Target, Object, ReadOnlyAction, &Result]()
		{
			Result = Target->SaveToConfigFile(Object, ReadOnlyAction);
		});
		OutRaised = Capture.GetCapturedMessage();
		return Result;
	}

	// Expects the save to succeed with Expected as the returned path and the file to hold the saved value.
	void ExpectSaved(const FString& Result, const FString& Raised, const FString& Expected)
	{
		TestEqual(TEXT("Raised error"), Raised, FString());
		TestEqual(TEXT("Returned path"), Result, Expected);
		TestTrue(TEXT("File holds the saved value"), ReadFile(Expected).Contains(TEXT("TestValue=42")));
	}

	// Expects the save to raise Reason with the file path, leaving the read-only file as it was.
	void ExpectRefused(const FString& Result, const FString& Raised, const TCHAR* Reason)
	{
		TestEqual(TEXT("Returned path"), Result, FString());
		TestTrue(FString::Printf(TEXT("Raises '%s' (raised '%s')"), Reason, *Raised), Raised.Contains(Reason));
		TestTrue(TEXT("Error names the file"), Raised.Contains(DefaultConfigFile));
		TestEqual(TEXT("File unchanged"), ReadFile(DefaultConfigFile), FString(OriginalContents));
		TestTrue(TEXT("File still read-only"), IFileManager::Get().IsReadOnly(*DefaultConfigFile));
	}

	void WriteReadOnlyFile(const FString& Filename)
	{
		TestTrue(TEXT("Wrote the config file"), FFileHelper::SaveStringToFile(FString(OriginalContents), *Filename, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
		TestTrue(TEXT("Made the config file read-only"), FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Filename, true));
	}

	// The GConfig branch of the plain config test classes; GetConfigName loads it when it isn't loaded yet.
	FConfigBranch* FindSavedSettingsBranch()
	{
		const FString ConfigName = USaveToConfigFileTestSavedSettings::StaticClass()->GetConfigName();
		return GConfig != nullptr ? GConfig->FindBranch(*ConfigName, ConfigName) : nullptr;
	}

	// Has source control report the Default ini as not yet in source control, as it does for a file a save creates.
	void SetNotSourceControlled(UE::SourceControl::Testing::FScopedFakeSourceControl& SourceControl)
	{
		UE::SourceControl::Testing::FFakeSourceControlStateData NewFileState;
		NewFileState.bIsSourceControlled = false;
		SourceControl.GetFake().SetStateFor(DefaultConfigFile, MoveTemp(NewFileState));
	}

	FString ReadFile(const FString& Filename)
	{
		FString Contents;
		FFileHelper::LoadFileToString(Contents, *Filename);
		return Contents;
	}

	void DeleteFile(const FString& Filename)
	{
		if (IFileManager::Get().FileExists(*Filename))
		{
			FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Filename, false);
			TestTrue(FString::Printf(TEXT("Deleted '%s'"), *Filename), IFileManager::Get().Delete(*Filename));
		}
	}

	// Deletes the test classes' files and their sections in GConfig, which the saves update.
	void DeleteTestConfig()
	{
		const UClass* TestClasses[] = {
			USaveToConfigFileTestDefaultSettings::StaticClass(),
			USaveToConfigFileTestProjectUserSettings::StaticClass(),
			USaveToConfigFileTestSavedSettings::StaticClass(),
			USaveToConfigFileTestPerObjectSettings::StaticClass(),
		};
		for (const UClass* TestClass : TestClasses)
		{
			if (GConfig != nullptr)
			{
				GConfig->RemoveSectionFromBranch(*TestClass->GetPathName(), *TestClass->GetConfigName());
			}
		}

		DeleteFile(FPaths::ConvertRelativePathToFull(GetDefault<USaveToConfigFileTestDefaultSettings>()->GetDefaultConfigFilename()));
		DeleteFile(FPaths::ConvertRelativePathToFull(GetDefault<USaveToConfigFileTestProjectUserSettings>()->GetProjectUserConfigFilename()));
		// A config name that is not a known one such as Engine names its saved file.
		DeleteFile(FPaths::ConvertRelativePathToFull(USaveToConfigFileTestSavedSettings::StaticClass()->GetConfigName()));
	}
END_DEFINE_SPEC(FSaveToConfigFileSpec)

void FSaveToConfigFileSpec::Define()
{
	using namespace UE::SourceControl::Testing;

	BeforeEach([this]()
	{
		Subsystem.Reset(NewObject<USettingsScriptingSubsystem>(GetTransientPackage()));
		Settings = GetMutableDefault<USaveToConfigFileTestDefaultSettings>();
		DefaultConfigFile = FPaths::ConvertRelativePathToFull(Settings->GetDefaultConfigFilename());
		DeleteTestConfig();
		Settings->TestValue = 42;
	});

	AfterEach([this]()
	{
		GetMutableDefault<USaveToConfigFileTestDefaultSettings>()->TestValue = 0;
		GetMutableDefault<USaveToConfigFileTestProjectUserSettings>()->TestValue = 0;
		GetMutableDefault<USaveToConfigFileTestSavedSettings>()->TestValue = 0;
		GetMutableDefault<USaveToConfigFileTestPerObjectSettings>()->TestValue = 0;
		DeleteTestConfig();
		Subsystem.Reset();
	});

	Describe(TEXT("A writable file"), [this]()
	{
		It(TEXT("Creates a missing Default ini and returns its path"), [this]()
		{
			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::Fail, Raised);
			ExpectSaved(Result, Raised, DefaultConfigFile);
			TestTrue(TEXT("File has the class section"), ReadFile(DefaultConfigFile).Contains(USaveToConfigFileTestDefaultSettings::StaticClass()->GetPathName()));
		});

		It(TEXT("Updates an existing Default ini and keeps its other sections"), [this]()
		{
			TestTrue(TEXT("Wrote the config file"), FFileHelper::SaveStringToFile(FString(OriginalContents), *DefaultConfigFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));

			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::Fail, Raised);
			ExpectSaved(Result, Raised, DefaultConfigFile);
			TestTrue(TEXT("Kept the other section"), ReadFile(DefaultConfigFile).Contains(TEXT("OtherKey=OtherValue")));
		});

		It(TEXT("Saves a projectuserconfig class to the project User ini"), [this]()
		{
			USaveToConfigFileTestProjectUserSettings* UserSettings = GetMutableDefault<USaveToConfigFileTestProjectUserSettings>();
			UserSettings->TestValue = 42;

			FString Raised;
			const FString Result = Save(UserSettings, EConfigFileReadOnlyAction::Fail, Raised);
			ExpectSaved(Result, Raised, FPaths::ConvertRelativePathToFull(UserSettings->GetProjectUserConfigFilename()));
			TestFalse(TEXT("No Default ini"), IFileManager::Get().FileExists(*DefaultConfigFile));
		});

		It(TEXT("Saves a plain config class to its file in Saved/Config, leaving the class defaults unchanged"), [this]()
		{
			USaveToConfigFileTestSavedSettings* Instance = NewObject<USaveToConfigFileTestSavedSettings>(GetTransientPackage());
			if (Instance == nullptr)
			{
				AddError(TEXT("Could not create the settings object"));
				return;
			}
			Instance->TestValue = 42;

			// The test config's file inherits Base.ini's [SectionsToSave], which keeps no test section, so let it keep every section.
			FConfigBranch* Branch = FindSavedSettingsBranch();
			if (Branch == nullptr)
			{
				AddError(TEXT("The test config has no config branch"));
				return;
			}
			const bool bCouldSaveAllSections = Branch->InMemoryFile.bCanSaveAllSections;
			Branch->InMemoryFile.bCanSaveAllSections = true;

			FString Raised;
			const FString Result = Save(Instance, EConfigFileReadOnlyAction::Fail, Raised);
			Branch->InMemoryFile.bCanSaveAllSections = bCouldSaveAllSections;

			ExpectSaved(Result, Raised, FPaths::ConvertRelativePathToFull(USaveToConfigFileTestSavedSettings::StaticClass()->GetConfigName()));
			TestTrue(TEXT("Saved under Saved/Config"), Result.StartsWith(FPaths::ConvertRelativePathToFull(FPaths::GeneratedConfigDir())));
			TestEqual(TEXT("Class default unchanged"), GetDefault<USaveToConfigFileTestSavedSettings>()->TestValue, 0);
		});

		It(TEXT("Raises for a plain config class whose section the file's SectionsToSave doesn't list"), [this]()
		{
			USaveToConfigFileTestSavedSettings* Instance = NewObject<USaveToConfigFileTestSavedSettings>(GetTransientPackage());
			FConfigBranch* Branch = FindSavedSettingsBranch();
			if (Instance == nullptr || Branch == nullptr)
			{
				AddError(TEXT("Could not create the settings object or find its config branch"));
				return;
			}
			Instance->TestValue = 42;

			const bool bCouldSaveAllSections = Branch->InMemoryFile.bCanSaveAllSections;
			Branch->InMemoryFile.bCanSaveAllSections = false;

			FString Raised;
			const FString Result = Save(Instance, EConfigFileReadOnlyAction::Fail, Raised);
			Branch->InMemoryFile.bCanSaveAllSections = bCouldSaveAllSections;

			TestEqual(TEXT("Returned path"), Result, FString());
			TestTrue(FString::Printf(TEXT("Raises about SectionsToSave (raised '%s')"), *Raised), Raised.Contains(TEXT("[SectionsToSave]")));
			TestTrue(TEXT("Error names the section"), Raised.Contains(USaveToConfigFileTestSavedSettings::StaticClass()->GetPathName()));
			TestFalse(TEXT("No file written"), IFileManager::Get().FileExists(*FPaths::ConvertRelativePathToFull(USaveToConfigFileTestSavedSettings::StaticClass()->GetConfigName())));
		});

		It(TEXT("Checks a perobjectconfig class default object against its class section"), [this]()
		{
			USaveToConfigFileTestPerObjectSettings* PerObjectDefaults = GetMutableDefault<USaveToConfigFileTestPerObjectSettings>();
			FConfigBranch* Branch = FindSavedSettingsBranch();
			if (Branch == nullptr)
			{
				AddError(TEXT("The test config has no config branch"));
				return;
			}
			PerObjectDefaults->TestValue = 42;

			// SaveConfig writes a class default object to its class section, not to a per-object one, so list only that.
			const FString ClassSection = USaveToConfigFileTestPerObjectSettings::StaticClass()->GetPathName();
			const bool bCouldSaveAllSections = Branch->InMemoryFile.bCanSaveAllSections;
			Branch->InMemoryFile.bCanSaveAllSections = false;
			Branch->InMemoryFile.AddUniqueToSection(TEXT("SectionsToSave"), TEXT("Section"), ClassSection);

			FString Raised;
			const FString Result = Save(PerObjectDefaults, EConfigFileReadOnlyAction::Fail, Raised);
			Branch->InMemoryFile.RemoveFromSection(TEXT("SectionsToSave"), TEXT("Section"), ClassSection);
			Branch->InMemoryFile.bCanSaveAllSections = bCouldSaveAllSections;

			ExpectSaved(Result, Raised, FPaths::ConvertRelativePathToFull(USaveToConfigFileTestPerObjectSettings::StaticClass()->GetConfigName()));
		});
	});

	Describe(TEXT("A missing Default ini"), [this]()
	{
		It(TEXT("Marks the file the save creates for add with CheckOut"), [this]()
		{
			FScopedFakeSourceControl SourceControl;
			SetNotSourceControlled(SourceControl);

			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::CheckOut, Raised);
			ExpectSaved(Result, Raised, DefaultConfigFile);
			TestEqual(TEXT("Marked for add once"), SourceControl.GetFake().NumMarkForAdds, 1);
			TestTrue(TEXT("Marked the Default ini"), SourceControl.GetFake().LastMarkedForAddFiles.Contains(DefaultConfigFile));
			TestEqual(TEXT("Nothing checked out"), SourceControl.GetFake().NumCheckOuts, 0);
		});

		It(TEXT("Raises with CheckOut when the file it creates cannot be marked for add, keeping the file"), [this]()
		{
			FScopedFakeSourceControl SourceControl;
			SetNotSourceControlled(SourceControl);
			SourceControl.GetFake().OperationsToFail = { FName(TEXT("MarkForAdd")) };

			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::CheckOut, Raised);
			TestTrue(FString::Printf(TEXT("Raises about the add (raised '%s')"), *Raised), Raised.Contains(TEXT("could not mark it for add")));
			TestTrue(TEXT("Error names the file"), Raised.Contains(DefaultConfigFile));
			TestEqual(TEXT("Returned path"), Result, DefaultConfigFile);
			TestTrue(TEXT("File holds the saved value"), ReadFile(DefaultConfigFile).Contains(TEXT("TestValue=42")));
		});

		It(TEXT("Leaves source control alone with MakeWritable"), [this]()
		{
			FScopedFakeSourceControl SourceControl;
			SetNotSourceControlled(SourceControl);

			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::MakeWritable, Raised);
			ExpectSaved(Result, Raised, DefaultConfigFile);
			TestEqual(TEXT("Nothing marked for add"), SourceControl.GetFake().NumMarkForAdds, 0);
			TestEqual(TEXT("Nothing checked out"), SourceControl.GetFake().NumCheckOuts, 0);
		});
	});

	Describe(TEXT("A read-only file"), [this]()
	{
		BeforeEach([this]()
		{
			WriteReadOnlyFile(DefaultConfigFile);
		});

		It(TEXT("Raises with Fail and leaves the file unchanged"), [this]()
		{
			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::Fail, Raised);
			ExpectRefused(Result, Raised, TEXT("the file is read-only; check it out"));
		});

		It(TEXT("Clears the read-only flag and saves with MakeWritable"), [this]()
		{
			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::MakeWritable, Raised);
			ExpectSaved(Result, Raised, DefaultConfigFile);
			TestFalse(TEXT("File is writable"), IFileManager::Get().IsReadOnly(*DefaultConfigFile));
			TestTrue(TEXT("Kept the other section"), ReadFile(DefaultConfigFile).Contains(TEXT("OtherKey=OtherValue")));
		});

		It(TEXT("Checks the file out and saves with CheckOut"), [this]()
		{
			// The fake provider checks files out without clearing the read-only flag, so SaveToConfigFile clears it.
			FScopedFakeSourceControl SourceControl;

			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::CheckOut, Raised);
			ExpectSaved(Result, Raised, DefaultConfigFile);
			TestEqual(TEXT("Checked out once"), SourceControl.GetFake().NumCheckOuts, 1);
			TestEqual(TEXT("Nothing marked for add"), SourceControl.GetFake().NumMarkForAdds, 0);
			TestFalse(TEXT("File is writable"), IFileManager::Get().IsReadOnly(*DefaultConfigFile));
		});

		It(TEXT("Raises with CheckOut when source control is not available"), [this]()
		{
			FScopedFakeSourceControl SourceControl;
			SourceControl.GetFake().bIsEnabled = false;

			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::CheckOut, Raised);
			ExpectRefused(Result, Raised, TEXT("source control is not available"));
			TestEqual(TEXT("Nothing checked out"), SourceControl.GetFake().NumCheckOuts, 0);
		});

		It(TEXT("Raises with CheckOut when the check-out fails"), [this]()
		{
			FScopedFakeSourceControl SourceControl;
			SourceControl.GetFake().OperationsToFail = { FName(TEXT("CheckOut")) };

			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::CheckOut, Raised);
			ExpectRefused(Result, Raised, TEXT("could not be checked out"));
		});
	});

	Describe(TEXT("An editor that hides Project Settings"), [this]()
	{
		BeforeEach([this]()
		{
			FGlobalTabmanager::Get()->GetTabPermissionList()->AddDenyListItem(TabPermissionOwner, FName("ProjectSettings"));
		});

		AfterEach([this]()
		{
			FGlobalTabmanager::Get()->GetTabPermissionList()->UnregisterOwner(TabPermissionOwner);
		});

		It(TEXT("Raises for a defaultconfig class and writes nothing"), [this]()
		{
			FString Raised;
			const FString Result = Save(Settings, EConfigFileReadOnlyAction::CheckOut, Raised);
			TestEqual(TEXT("Returned path"), Result, FString());
			TestTrue(FString::Printf(TEXT("Raises about Project Settings (raised '%s')"), *Raised), Raised.Contains(TEXT("Project Settings aren't available")));
			TestTrue(TEXT("Error names the file"), Raised.Contains(DefaultConfigFile));
			TestFalse(TEXT("No Default ini"), IFileManager::Get().FileExists(*DefaultConfigFile));
		});

		It(TEXT("Still saves a projectuserconfig class"), [this]()
		{
			USaveToConfigFileTestProjectUserSettings* UserSettings = GetMutableDefault<USaveToConfigFileTestProjectUserSettings>();
			UserSettings->TestValue = 42;

			FString Raised;
			const FString Result = Save(UserSettings, EConfigFileReadOnlyAction::Fail, Raised);
			ExpectSaved(Result, Raised, FPaths::ConvertRelativePathToFull(UserSettings->GetProjectUserConfigFilename()));
		});
	});

	Describe(TEXT("Invalid input"), [this]()
	{
		It(TEXT("Raises for a null object"), [this]()
		{
			FString Raised;
			const FString Result = Save(nullptr, EConfigFileReadOnlyAction::Fail, Raised);
			TestEqual(TEXT("Returned path"), Result, FString());
			TestTrue(TEXT("Raises for the null object"), Raised.Contains(TEXT("SaveToConfigFile: ConfigObject is null")));
		});

		It(TEXT("Raises for an object whose class is not a config class"), [this]()
		{
			USettingsScriptingSubsystem* NotConfig = Subsystem.Get();
			if (NotConfig == nullptr)
			{
				AddError(TEXT("No SettingsScriptingSubsystem"));
				return;
			}

			FString Raised;
			const FString Result = Save(NotConfig, EConfigFileReadOnlyAction::Fail, Raised);
			TestEqual(TEXT("Returned path"), Result, FString());
			TestTrue(TEXT("Raises for the class"), Raised.Contains(TEXT("is not a config class")));
			TestTrue(TEXT("Error names the object"), Raised.Contains(NotConfig->GetPathName()));
		});

		It(TEXT("Raises for a plain config class when config file writes are disabled"), [this]()
		{
			FConfigCacheIni* Config = GConfig;
			if (Config == nullptr || Config->AreFileOperationsDisabled())
			{
				AddError(TEXT("Config file writes must be enabled to run this test"));
				return;
			}

			FString Raised;
			Config->DisableFileOperations();
			const FString Result = Save(GetMutableDefault<USaveToConfigFileTestSavedSettings>(), EConfigFileReadOnlyAction::Fail, Raised);
			Config->EnableFileOperations();
			TestEqual(TEXT("Returned path"), Result, FString());
			TestTrue(TEXT("Raises for disabled writes"), Raised.Contains(TEXT("config file writes are disabled")));
		});

		It(TEXT("Logs the error for a native caller"), [this]()
		{
			USettingsScriptingSubsystem* Target = Subsystem.Get();
			if (Target == nullptr)
			{
				AddError(TEXT("No SettingsScriptingSubsystem"));
				return;
			}

			AddExpectedError(TEXT("SaveToConfigFile: ConfigObject is null"), EAutomationExpectedErrorFlags::Contains, 1);
			TestEqual(TEXT("Returned path"), Target->SaveToConfigFile(nullptr), FString());
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
