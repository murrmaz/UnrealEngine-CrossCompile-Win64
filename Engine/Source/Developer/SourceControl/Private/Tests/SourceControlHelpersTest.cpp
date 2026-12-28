// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "HAL/Platform.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AssetRegistry/IAssetRegistry.h"
#include "Blueprint/ScriptExceptionCapture.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "Containers/Ticker.h"
#include "Containers/UnrealString.h"
#include "Internationalization/Text.h"
#include "Misc/AssertionMacros.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/NamePermissionList.h"
#include "Features/IModularFeatures.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "ISourceControlModule.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/Timespan.h"
#include "SourceControlHelpers.h"
#include "SourceControlModule.h"
#include "SourceControlSubmitOverride.h"
#include "SourceControlTestPermissionProvider.h"
#include "SourceControlToolPathPermissions.h"
#include "Tests/FakeSourceControlProvider.h"
#include "ToolsetCore/ToolsetPermissionProvider.h"
#include "ToolsetCore/ToolsetProvider.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "ToolsetCore/ToolsetRegistrar.h"
#include "UObject/NameTypes.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

namespace
{
	// Real engine asset the fake provider is keyed on. DefaultMaterial is tiny, always loaded at editor
	// startup, and lives in /Engine so it never collides with project content.
	const TCHAR* const TestAssetPath = TEXT("/Engine/EngineMaterials/DefaultMaterial");

	// Menu used to enable or configure the provider.
	const TCHAR* const SourceControlOffAction = TEXT("Revision Control > Connect to Revision Control");
#if WITH_EDITOR
	const TCHAR* const ValidatorErrorText = TEXT("fake validator error");
#endif

	// Stands in for a tool call serviced from SavePackage's slow-task progress: raises the saving flag the way FScopedSavingFlag does.
	struct FScopedPackageSave
	{
		FScopedPackageSave()
			: bWasSaving(UE::IsSavingPackage())
		{
			UE::SetIsSavingPackage(true);
		}
		~FScopedPackageSave()
		{
			UE::SetIsSavingPackage(bWasSaving);
		}

		bool bWasSaving;
	};

	// Holds what a latent ValidateChangelist test needs until its result completes.
	struct FPendingValidation
	{
		UE::SourceControl::Testing::FScopedFakeSourceControl SourceControl;
		UE::SourceControl::Testing::FScopedFakeChangelistValidation Validation{ EDataValidationResult::Valid };
		TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result;
	};

	TSharedRef<FPathPermissionList> MakeFolderList(TConstArrayView<const TCHAR*> AllowedFolders, TConstArrayView<const TCHAR*> DeniedFolders = {})
	{
		const FName Owner("SourceControlHelpersSpec");
		TSharedRef<FPathPermissionList> List = MakeShared<FPathPermissionList>();
		for (const TCHAR* Folder : AllowedFolders)
		{
			List->AddAllowListItem(Owner, Folder);
		}
		for (const TCHAR* Folder : DeniedFolders)
		{
			List->AddDenyListItem(Owner, Folder);
		}
		return List;
	}
}

#if WITH_EDITOR
namespace SourceControlHelpersSpecToolset
{
	TArray<FName> GetRestrictedHiddenTools()
	{
		return {
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Sync),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, SubmitChanges),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, SubmitChangelist),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, RestoreAsLatest),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, CreateBranch),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, DeleteBranch),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, RestoreBranch),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, PushBranch),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, SwitchBranch),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, MergeBranch),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ListBranches),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryBranch),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, CreateChangelist),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, MoveFilesToChangelist),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, EditChangelistDescription),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ShelveChangelist),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, UnshelveChangelist),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, DeleteShelvedFiles),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Download),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, LoadAssetFromFile),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Delete),
		};
	}

	TArray<FName> GetRestrictedVisibleTools()
	{
		return {
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, GetAssetSourceControlState),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ListAssetRevisions),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, LoadAssetRevision),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, GetCheckedOutAssets),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ListChangelists),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, GetChangelistFiles),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ValidateChangelist),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ListSubmittedChangelists),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryChangelistDetails),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ValidateChanges),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryStates),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryProvider),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Connect),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryHistory),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryChangedFiles),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryFileLocations),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryWorkspaceRevision),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryRevisionOrder),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Add),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, CheckOut),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Revert),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, RevertUnchanged),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Resolve),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ResolveMine),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ResolveTheirs),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ResolveComplete),
		};
	}

	TSet<FName> GetAICallableTools()
	{
		TSet<FName> Tools;
		for (TFieldIterator<UFunction> FunctionIt(USourceControlHelpers::StaticClass(), EFieldIterationFlags::None); FunctionIt; ++FunctionIt)
		{
			if (FunctionIt->HasMetaData(TEXT("AICallable")))
			{
				Tools.Add(FunctionIt->GetFName());
			}
		}
		return Tools;
	}
}
#endif

BEGIN_DEFINE_SPEC(FSourceControlHelpersSpec, "Editor.SourceControl.Helpers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	// RaiseScriptError only reports from inside a script frame, which a direct C++ call does not have.
	FString CaptureRaisedErrors(TFunction<void()> Call) const
	{
		FScopedScriptExceptionCapture Capture;
		FScopedScriptExceptionCapture::CallWithinScriptContext(MoveTemp(Call));
		return Capture.GetCapturedMessage();
	}

	void ExpectRaised(const FString& ExpectedMessage, TFunction<void()> Call)
	{
		TestTrue(*FString::Printf(TEXT("Raises '%s'"), *ExpectedMessage),
			CaptureRaisedErrors(MoveTemp(Call)).Contains(ExpectedMessage));
	}

	void ExpectNoneRaised(TFunction<void()> Call)
	{
		TestEqual(TEXT("Raised error"), CaptureRaisedErrors(MoveTemp(Call)), FString());
	}

#if WITH_EDITOR
	// SubmitChangelist and SubmitChanges tests: the editor's real submit override, saved while a test's is bound,
	// plus what the test's override was called with and what it replies.
	FSubmitOverrideDelegate SavedSubmitOverride;
	TArray<SSubmitOverrideParameters> SubmitOverrideCalls;
	FSubmitOverrideReply SubmitOverrideReply = FSubmitOverrideReply::Handled;

	// Makes changelist validation report Valid for the SubmitChangelist tests, rather than depending on
	// whichever validators the editor has installed.
	TUniquePtr<UE::SourceControl::Testing::FScopedFakeChangelistValidation> ValidationScope;
#endif

	// The path checks' inputs. Reset before replacing, since scopes nest.
	TUniquePtr<UE::SourceControl::Private::ToolPathPermissions::FScopedTestOverride> PathPermissionsOverride;

	// Validation waits for the asset registry to finish scanning, so these tests expect it to be idle.
	bool IsAssetRegistryIdle()
	{
		const IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
		if (AssetRegistry && AssetRegistry->IsLoadingAssets())
		{
			AddWarning(TEXT("Skipped: the asset registry is still scanning, which validation waits for"));
			return false;
		}
		return true;
	}
END_DEFINE_SPEC(FSourceControlHelpersSpec)

void FSourceControlHelpersSpec::Define()
{
	using namespace UE::SourceControl::Testing;

	// The editor running the tests may restrict folders, as UEFN does, so the checks start off.
	BeforeEach([this]()
	{
		PathPermissionsOverride.Reset();
		PathPermissionsOverride = MakeUnique<UE::SourceControl::Private::ToolPathPermissions::FScopedTestOverride>(nullptr, nullptr, TArray<FString>());
	});

	AfterEach([this]()
	{
		PathPermissionsOverride.Reset();
	});

	// The fake provider fires async completion delegates synchronously during Execute(), so each test
	// reads its async result right after the call. A TStrongObjectPtr keeps the result from being
	// collected before the assertions run.

	Describe(TEXT("ListAssetRevisions"), [this]()
	{
		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TestAssetPath));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"), Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors on an empty AssetPath"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the missing asset"), Result->Error.Contains(TEXT("Asset does not exist")));
		});

		It(TEXT("Errors on a nonexistent asset path"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TEXT("/Game/DoesNotExist/NoSuchAsset")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the missing asset"), Result->Error.Contains(TEXT("Asset does not exist")));
		});

		It(TEXT("Errors when async dispatch fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bAsyncDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TestAssetPath));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the history query failure"), Result->Error.Contains(TEXT("failed to query source control history")));
		});

		It(TEXT("Errors when the async operation fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bAsyncOperationFails = true;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TestAssetPath));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions query failure"),
				Result->Error.Contains(TEXT("failed to query source control history")));
		});

		It(TEXT("Errors when the file has no history"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TestAssetPath));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions no checked-in version"), Result->Error.Contains(TEXT("no checked-in version")));
		});

		It(TEXT("Includes the provider's error messages when the async operation fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bAsyncOperationFails = true;
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TestAssetPath));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 says no")));
		});

		It(TEXT("Fails once when the provider fails the operation and also fails the dispatch"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bAsyncOperationFailsAndDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TestAssetPath));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions query failure"),
				Result->Error.Contains(TEXT("failed to query source control history")));
		});

		It(TEXT("Returns the revision history newest-first"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}

			const FDateTime Newer(2026, 5, 19, 10, 0, 0);
			const FDateTime Older(2026, 5, 18, 9, 0, 0);

			FFakeSourceControlStateData StateData;
			FFakeAssetRevisionData R2;
			R2.Revision = TEXT("2");
			R2.RevisionNumber = 2;
			R2.Changelist = 12346;
			R2.UserName = TEXT("alice");
			R2.Action = TEXT("edit");
			R2.Date = Newer;
			R2.Description = TEXT("Second checkin");
			StateData.History.Add(MoveTemp(R2));

			FFakeAssetRevisionData R1;
			R1.Revision = TEXT("1");
			R1.RevisionNumber = 1;
			R1.Changelist = INDEX_NONE;
			R1.UserName = TEXT("bob");
			R1.Action = TEXT("add");
			R1.Date = Older;
			R1.Description = TEXT("Initial");
			StateData.History.Add(MoveTemp(R1));

			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));

			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(
				USourceControlHelpers::ListAssetRevisions(TestAssetPath));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			if (!TestEqual(TEXT("Two entries"), Result->Value.Num(), 2))
			{
				return;
			}

			const FSourceControlRevisionInfo& First = Result->Value[0];
			TestEqual(TEXT("First.Revision"), First.Revision, FString(TEXT("2")));
			TestEqual(TEXT("First.Changelist"), First.Changelist, 12346);
			TestEqual(TEXT("First.UserName"), First.UserName, FString(TEXT("alice")));
			TestEqual(TEXT("First.Action"), First.Action, FString(TEXT("edit")));
			TestTrue(TEXT("First.Date"), First.Date == Newer);
			TestEqual(TEXT("First.Description"), First.Description, FString(TEXT("Second checkin")));

			const FSourceControlRevisionInfo& Second = Result->Value[1];
			TestEqual(TEXT("Second.Revision"), Second.Revision, FString(TEXT("1")));
			TestEqual(TEXT("Second.Changelist is -1 when the provider has none"), Second.Changelist, -1);
			TestEqual(TEXT("Second.UserName"), Second.UserName, FString(TEXT("bob")));
			TestEqual(TEXT("Second.Action"), Second.Action, FString(TEXT("add")));
			TestTrue(TEXT("Second.Date"), Second.Date == Older);
			TestEqual(TEXT("Second.Description"), Second.Description, FString(TEXT("Initial")));
		});
	});

	Describe(TEXT("GetCheckedOutAssets"), [this]()
	{
		It(TEXT("Lists the content path of a checked-out asset and omits non-content files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString AssetFile = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), AssetFile.IsEmpty()))
			{
				return;
			}
			const FString SourceFile = FPaths::ConvertRelativePathToFull(
				FPaths::ProjectDir() / TEXT("Source/FakeChangelistFile.cpp"));
			FFakeSourceControlStateData AssetState;
			AssetState.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(AssetFile, MoveTemp(AssetState));
			FFakeSourceControlStateData SourceState;
			SourceState.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(SourceFile, MoveTemp(SourceState));

			TArray<FString> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::GetCheckedOutAssets();
			});
			TestEqual(TEXT("Only the asset is listed"), Result, TArray<FString>{ TestAssetPath });
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::GetCheckedOutAssets();
			});
		});

		It(TEXT("Omits a config file under the mounted /Config/ root"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString ConfigFile = FPaths::ConvertRelativePathToFull(
				FPaths::ProjectConfigDir() / TEXT("DefaultFakeChangelistSettings.ini"));
			FFakeSourceControlStateData ConfigState;
			ConfigState.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(ConfigFile, MoveTemp(ConfigState));

			TArray<FString> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::GetCheckedOutAssets();
			});
			TestTrue(TEXT("Nothing is listed"), Result.IsEmpty());
		});

		It(TEXT("Omits an absolute path outside every mounted content root"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeSourceControlStateData UnmappedState;
			UnmappedState.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(TEXT("/tmp/Foo.uasset"), MoveTemp(UnmappedState));

			TArray<FString> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::GetCheckedOutAssets();
			});
			TestTrue(TEXT("Nothing is listed"), Result.IsEmpty());
		});
	});

	Describe(TEXT("ListChangelists"), [this]()
	{
		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::ListChangelists();
			});
		});

		It(TEXT("Raises that Connect reconnects a provider that is on but offline"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsAvailable = false;
			ExpectRaised(TEXT("call Connect to reconnect"), []()
			{
				USourceControlHelpers::ListChangelists();
			});
		});

		It(TEXT("Raises when the provider does not use changelists"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bUsesChangelists = false;
			ExpectRaised(TEXT("does not use changelists"), []()
			{
				USourceControlHelpers::ListChangelists();
			});
		});

		It(TEXT("Raises when the changelists cannot be refreshed"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bSyncOperationFails = true;
			ExpectRaised(TEXT("failed to refresh the pending changelists"), []()
			{
				USourceControlHelpers::ListChangelists();
			});
		});

		It(TEXT("Refreshes the changelists with their files and shelved files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			ExpectNoneRaised([]()
			{
				USourceControlHelpers::ListChangelists();
			});
			TestTrue(TEXT("Requested files"), Scoped.GetFake().bLastChangelistsUpdateRequestedFiles);
			TestTrue(TEXT("Requested shelved files"), Scoped.GetFake().bLastChangelistsUpdateRequestedShelvedFiles);
		});

		It(TEXT("Lists the pending changelists, including the default one"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData DefaultChangelist{ TEXT("default") };
			DefaultChangelist.bIsDefault = true;
			DefaultChangelist.bSupportsPersistentDescription = false;
			DefaultChangelist.NumFiles = 3;
			Scoped.GetFake().AddChangelist(MoveTemp(DefaultChangelist));
			FFakeChangelistData Numbered{ TEXT("111"), TEXT("Fix the thing") };
			Numbered.NumFiles = 1;
			Scoped.GetFake().AddChangelist(MoveTemp(Numbered));

			TArray<FSourceControlChangelistInfo> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::ListChangelists();
			});
			if (!TestEqual(TEXT("Two changelists"), Result.Num(), 2))
			{
				return;
			}
			TestEqual(TEXT("Default identifier"), Result[0].Identifier, FString(TEXT("default")));
			TestTrue(TEXT("Default is flagged"), Result[0].bIsDefault);
			TestEqual(TEXT("Default file count"), Result[0].NumFiles, 3);
			TestEqual(TEXT("Numbered identifier"), Result[1].Identifier, FString(TEXT("111")));
			TestFalse(TEXT("Numbered is not default"), Result[1].bIsDefault);
			TestEqual(TEXT("Numbered description"), Result[1].Description, FString(TEXT("Fix the thing")));
			TestEqual(TEXT("Numbered file count"), Result[1].NumFiles, 1);
		});
	});

	Describe(TEXT("GetChangelistFiles"), [this]()
	{
		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::GetChangelistFiles(TEXT("111"));
			});
		});

		It(TEXT("Raises when the changelist does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("changelist does not exist"), []()
			{
				USourceControlHelpers::GetChangelistFiles(TEXT("111"));
			});
		});

		It(TEXT("Raises when the changelists cannot be refreshed"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bSyncOperationFails = true;
			ExpectRaised(TEXT("failed to refresh the pending changelists"), []()
			{
				USourceControlHelpers::GetChangelistFiles(TEXT("111"));
			});
		});

		It(TEXT("Lists content and non-content files with their content paths"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString AssetFile = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), AssetFile.IsEmpty()))
			{
				return;
			}
			// Under the project's Source folder rather than Saved, which the engine mounts as a content root.
			const FString SourceFile = FPaths::ConvertRelativePathToFull(
				FPaths::ProjectDir() / TEXT("Source/FakeChangelistFile.cpp"));
			FFakeChangelistData Data{ TEXT("111"), TEXT("desc") };
			Data.Files = { AssetFile, SourceFile };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));

			TArray<FSourceControlChangelistFileInfo> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::GetChangelistFiles(TEXT("111"));
			});
			if (!TestEqual(TEXT("Two files"), Result.Num(), 2))
			{
				return;
			}
			TestEqual(TEXT("Asset file path"), Result[0].FilePath, AssetFile);
			TestEqual(TEXT("Asset content path"), Result[0].ContentPath, FString(TestAssetPath));
			TestEqual(TEXT("Asset action"), Result[0].Action, FString(TEXT("edit")));
			TestEqual(TEXT("Source file path"), Result[1].FilePath, SourceFile);
			TestEqual(TEXT("Source file has no content path"), Result[1].ContentPath, FString());
		});

		It(TEXT("Gives no content path to an absolute path outside every mounted content root"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111"), TEXT("desc") };
			Data.Files = { TEXT("/tmp/Foo.uasset") };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));

			TArray<FSourceControlChangelistFileInfo> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::GetChangelistFiles(TEXT("111"));
			});
			if (!TestEqual(TEXT("One file"), Result.Num(), 1))
			{
				return;
			}
			TestEqual(TEXT("File path"), Result[0].FilePath, FString(TEXT("/tmp/Foo.uasset")));
			TestEqual(TEXT("No content path"), Result[0].ContentPath, FString());
		});
	});

	Describe(TEXT("CreateChangelist"), [this]()
	{
		// Seeds the test asset as checked out by the user, so it has something pending to move.
		auto SeedCheckedOut = [](FScopedFakeSourceControl& Scoped)
		{
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			FFakeSourceControlStateData Seed;
			Seed.Filename = LocalPath;
			Seed.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(Seed));
		};

		It(TEXT("Errors when description is empty"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions description"), Result->Error.Contains(TEXT("description must not be empty")));
		});

		It(TEXT("Creates an empty changelist when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().NextChangelistIdentifier = TEXT("987654");
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({}, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Value is the new CL identifier"), Result->Value, FString(TEXT("987654")));
			TestEqual(TEXT("No files moved"), Scoped.GetFake().LastMovedChangelistId, FString());
		});

		It(TEXT("Moves a local file path into the new changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalFile = FPaths::ConvertRelativePathToFull(
				FPaths::ProjectSavedDir() / TEXT("FakeChangelistFile.cpp"));
			FFakeSourceControlStateData Seed;
			Seed.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(LocalFile, MoveTemp(Seed));
			Scoped.GetFake().NextChangelistIdentifier = TEXT("987654");
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ LocalFile }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Moved into the new changelist"),
				Scoped.GetFake().LastMovedChangelistId, FString(TEXT("987654")));
			TestEqual(TEXT("Moved the local file"), Scoped.GetFake().LastMovedFiles, TArray<FString>{ LocalFile });
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"), Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the provider does not use changelists"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bUsesChangelists = false;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions changelists"), Result->Error.Contains(TEXT("does not use changelists")));
		});

		It(TEXT("Errors when an asset that does not exist has nothing pending"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TEXT("/Game/DoesNotExist/NoSuchAsset") }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions nothing pending"), Result->Error.Contains(TEXT("nothing pending")));
		});

		It(TEXT("Errors when an asset has nothing pending"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions nothing pending"), Result->Error.Contains(TEXT("nothing pending")));
		});

		It(TEXT("Errors when async dispatch fails"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().bAsyncDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions create failure"), Result->Error.Contains(TEXT("failed to create new changelist")));
		});

		It(TEXT("Errors when the new-changelist op fails"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().bAsyncOperationFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions create failure"), Result->Error.Contains(TEXT("failed to create new changelist")));
		});

		It(TEXT("Includes the provider's error messages when the new-changelist op fails"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().bAsyncOperationFails = true;
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions create failure"), Result->Error.Contains(TEXT("failed to create new changelist")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 says no")));
		});

		It(TEXT("Fails once when the provider fails the operation and also fails the dispatch"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().bAsyncOperationFailsAndDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("desc")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions create failure"), Result->Error.Contains(TEXT("failed to create new changelist")));
		});

		It(TEXT("Returns the new changelist identifier on success"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().NextChangelistIdentifier = TEXT("987654");
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("Group these edits")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Value is the new CL identifier"), Result->Value, FString(TEXT("987654")));
		});
	});

	Describe(TEXT("MoveFilesToChangelist"), [this]()
	{
		// Seeds the test asset as checked out by the user, so it has something pending to move.
		auto SeedCheckedOut = [](FScopedFakeSourceControl& Scoped)
		{
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			FFakeSourceControlStateData Seed;
			Seed.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(Seed));
		};

		It(TEXT("Errors when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), {}));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions files"), Result->Error.Contains(TEXT("at least one file required")));
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), { TestAssetPath }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"), Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the changelist does not exist"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), { TestAssetPath }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing changelist"), Result->Error.Contains(TEXT("changelist does not exist")));
		});

		It(TEXT("Errors when a file has nothing pending"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), { TestAssetPath }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions nothing pending"), Result->Error.Contains(TEXT("nothing pending")));
		});

		It(TEXT("Errors when async dispatch fails"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Scoped.GetFake().bAsyncDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), { TestAssetPath }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions move failure"), Result->Error.Contains(TEXT("failed to move files")));
		});

		It(TEXT("Includes the provider's error messages when the async operation fails"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Scoped.GetFake().bAsyncOperationFails = true;
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), { TestAssetPath }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions move failure"), Result->Error.Contains(TEXT("failed to move files")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 says no")));
		});

		It(TEXT("Fails once when the provider fails the operation and also fails the dispatch"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Scoped.GetFake().bAsyncOperationFailsAndDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), { TestAssetPath }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions move failure"), Result->Error.Contains(TEXT("failed to move files")));
		});

		It(TEXT("Moves a content path into the changelist"), [this, SeedCheckedOut]()
		{
			FScopedFakeSourceControl Scoped;
			SeedCheckedOut(Scoped);
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), { TestAssetPath }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Moved into the changelist"), Scoped.GetFake().LastMovedChangelistId, FString(TEXT("111")));
			if (TestEqual(TEXT("One file moved"), Scoped.GetFake().LastMovedFiles.Num(), 1))
			{
				TestTrue(TEXT("The asset's file was moved"),
					Scoped.GetFake().LastMovedFiles[0].EndsWith(TEXT("DefaultMaterial.uasset")));
			}
		});

		It(TEXT("Moves a local file path into the changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalFile = FPaths::ConvertRelativePathToFull(
				FPaths::ProjectSavedDir() / TEXT("FakeChangelistFile.cpp"));
			FFakeSourceControlStateData Seed;
			Seed.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(LocalFile, MoveTemp(Seed));
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::MoveFilesToChangelist(TEXT("111"), { LocalFile }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Moved the local file"), Scoped.GetFake().LastMovedFiles, TArray<FString>{ LocalFile });
		});
	});

	Describe(TEXT("EditChangelistDescription"), [this]()
	{
		It(TEXT("Errors when description is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("old") });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::EditChangelistDescription(TEXT("111"), TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions description"), Result->Error.Contains(TEXT("description must not be empty")));
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::EditChangelistDescription(TEXT("111"), TEXT("new")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"), Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the changelist does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::EditChangelistDescription(TEXT("111"), TEXT("new")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing changelist"), Result->Error.Contains(TEXT("changelist does not exist")));
		});

		It(TEXT("Errors when the changelist cannot hold a description"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("default") };
			Data.bSupportsPersistentDescription = false;
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::EditChangelistDescription(TEXT("default"), TEXT("new")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error points at CreateChangelist"), Result->Error.Contains(TEXT("CreateChangelist")));
			TestEqual(TEXT("Nothing was edited"), Scoped.GetFake().LastEditedDescription, FString());
		});

		It(TEXT("Errors when async dispatch fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("old") });
			Scoped.GetFake().bAsyncDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::EditChangelistDescription(TEXT("111"), TEXT("new")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions update failure"), Result->Error.Contains(TEXT("failed to update the description")));
		});

		It(TEXT("Includes the provider's error messages when the async operation fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("old") });
			Scoped.GetFake().bAsyncOperationFails = true;
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::EditChangelistDescription(TEXT("111"), TEXT("new")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions update failure"), Result->Error.Contains(TEXT("failed to update the description")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 says no")));
		});

		It(TEXT("Fails once when the provider fails the operation and also fails the dispatch"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("old") });
			Scoped.GetFake().bAsyncOperationFailsAndDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::EditChangelistDescription(TEXT("111"), TEXT("new")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions update failure"), Result->Error.Contains(TEXT("failed to update the description")));
		});

		It(TEXT("Sets the new description on the changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("old") });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::EditChangelistDescription(TEXT("111"), TEXT("new description")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Edited changelist"), Scoped.GetFake().LastEditedChangelistId, FString(TEXT("111")));
			TestEqual(TEXT("New description"), Scoped.GetFake().LastEditedDescription, FString(TEXT("new description")));
		});
	});

	Describe(TEXT("ValidateChangelist"), [this]()
	{
		It(TEXT("Errors when source control is off"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			FScopedFakeChangelistValidation Validation(EDataValidationResult::Valid);
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(
				USourceControlHelpers::ValidateChangelist(TEXT("12345")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the provider does not use changelists"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			FScopedFakeChangelistValidation Validation(EDataValidationResult::Valid);
			Scoped.GetFake().bUsesChangelists = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(
				USourceControlHelpers::ValidateChangelist(TEXT("12345")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions changelists"), Result->Error.Contains(TEXT("does not use changelists")));
		});

		It(TEXT("Errors when the changelist does not exist"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			FScopedFakeChangelistValidation Validation(EDataValidationResult::Valid);
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(
				USourceControlHelpers::ValidateChangelist(TEXT("12345")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing changelist"), Result->Error.Contains(TEXT("changelist does not exist")));
		});

		It(TEXT("Errors when no validator is registered"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			FScopedFakeChangelistValidation NoValidation;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(
				USourceControlHelpers::ValidateChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the missing validator"), Result->Error.Contains(TEXT("no changelist validator is registered")));
		});

		It(TEXT("Reports Invalid with the validator's error when validation fails"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			FScopedFakeChangelistValidation Validation(EDataValidationResult::Invalid, { INVTEXT("bad asset") });
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(
				USourceControlHelpers::ValidateChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Verdict is Invalid"), Result->Value.Verdict == EDataValidationResult::Invalid);
			TestEqual(TEXT("Errors"), Result->Value.Errors, TArray<FString>{ TEXT("bad asset") });
		});

		It(TEXT("Reports Valid with no errors when validation passes, asking for a silent run"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			FScopedFakeChangelistValidation Validation(EDataValidationResult::Valid);
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(
				USourceControlHelpers::ValidateChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Verdict is Valid"), Result->Value.Verdict == EDataValidationResult::Valid);
			TestEqual(TEXT("No errors"), Result->Value.Errors.Num(), 0);
			TestEqual(TEXT("Validated the changelist"), Validation.ValidatedChangelistIds, TArray<FString>{ TEXT("111") });
			TestTrue(TEXT("Asked for a silent run"), Validation.bLastValidationWasSilent);
		});

		LatentIt(TEXT("Completes once the asset registry has finished scanning"), FTimespan::FromSeconds(120),
			[this](const FDoneDelegate& Done)
		{
			TSharedRef<FPendingValidation> Pending = MakeShared<FPendingValidation>();
			Pending->SourceControl.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Pending->Result.Reset(USourceControlHelpers::ValidateChangelist(TEXT("111")));

			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda(
				[this, Pending, Done](float)
				{
					if (!Pending->Result->bIsComplete)
					{
						return true;
					}
					TestEqual(TEXT("No error"), Pending->Result->Error, FString());
					TestTrue(TEXT("Verdict is Valid"), Pending->Result->Value.Verdict == EDataValidationResult::Valid);
					const IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
					TestTrue(TEXT("Asset registry finished scanning before validation ran"),
						!AssetRegistry || !AssetRegistry->IsLoadingAssets());
					Done.ExecuteIfBound();
					return false;
				}), 0.1f);
		});
	});

#if WITH_EDITOR
	Describe(TEXT("ShelveChangelist"), [this]()
	{
		It(TEXT("Errors when the changelist identifier is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions identifier"), Result->Error.Contains(TEXT("identifier must not be empty")));
		});

		It(TEXT("Errors when source control is unavailable"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions source control"), Result->Error.Contains(TEXT("source control")));
		});

		It(TEXT("Errors when the changelist does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing changelist"), Result->Error.Contains(TEXT("changelist does not exist")));
		});

		It(TEXT("Errors when the provider cannot shelve"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111") });
			Scoped.GetFake().UnsupportedOperations = { FName("Shelve") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the provider"), Result->Error.Contains(TEXT("provider cannot shelve")));
			TestEqual(TEXT("Nothing was shelved"), Scoped.GetFake().LastShelvedChangelistId, FString());
		});

		It(TEXT("Errors for the default changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("default") };
			Data.bIsDefault = true;
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("default")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the default changelist"), Result->Error.Contains(TEXT("is the default changelist")));
			TestTrue(TEXT("Error points at CreateChangelist"), Result->Error.Contains(TEXT("CreateChangelist")));
			TestEqual(TEXT("Nothing was shelved"), Scoped.GetFake().LastShelvedChangelistId, FString());
		});

		It(TEXT("Errors when the changelist has no files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111") };
			Data.NumFiles = 0;
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions no files"), Result->Error.Contains(TEXT("has no files to shelve")));
			TestEqual(TEXT("Nothing was shelved"), Scoped.GetFake().LastShelvedChangelistId, FString());
		});

		It(TEXT("Includes the provider's error messages when the async operation fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111") });
			Scoped.GetFake().bAsyncOperationFails = true;
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions shelve failure"), Result->Error.Contains(TEXT("failed to shelve changelist 111")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 says no")));
		});

		It(TEXT("Fails once when the provider fails the operation and also fails the dispatch"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111") });
			Scoped.GetFake().bAsyncOperationFailsAndDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions shelve failure"), Result->Error.Contains(TEXT("failed to shelve changelist 111")));
		});

		It(TEXT("Errors with the provider's reason when the shelve succeeds for only some files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111") });
			Scoped.GetFake().PartialSuccessErrorMessages.Add(TEXT("Shelve"), { FText::FromString(TEXT("p4 skipped a file")) });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions shelve failure"), Result->Error.Contains(TEXT("failed to shelve changelist 111")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 skipped a file")));
		});

		It(TEXT("Errors when the provider fails the shelve without a reason"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111") });
			Scoped.GetFake().OperationsToFail = { FName("Shelve") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions shelve failure"), Result->Error.Contains(TEXT("failed to shelve changelist 111")));
			TestEqual(TEXT("Nothing was shelved"), Scoped.GetFake().LastShelvedChangelistId, FString());
		});

		It(TEXT("Shelves every file of the changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString FileA = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ShelveFileA.txt"));
			const FString FileB = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ShelveFileB.txt"));
			FFakeChangelistData Data{ TEXT("111") };
			Data.Files = { FileA, FileB };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Shelved changelist"), Scoped.GetFake().LastShelvedChangelistId, FString(TEXT("111")));
			TestEqual(TEXT("Shelved the changelist's files by name"), Scoped.GetFake().LastShelvedFiles, TArray<FString>{ FileA, FileB });
		});

		It(TEXT("Passes the changelist description to the provider"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111"), TEXT("Work in progress") };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ShelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Shelve carried the description"), Scoped.GetFake().LastShelvedDescription, FString(TEXT("Work in progress")));
		});
	});

	Describe(TEXT("UnshelveChangelist"), [this]()
	{
		It(TEXT("Errors when the changelist identifier is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions identifier"), Result->Error.Contains(TEXT("identifier must not be empty")));
		});

		It(TEXT("Errors when the changelist does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing changelist"), Result->Error.Contains(TEXT("changelist does not exist")));
		});

		It(TEXT("Errors when the provider cannot unshelve"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { TEXT("D:/Project/Content/ShelvedFile.uasset") };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			Scoped.GetFake().UnsupportedOperations = { FName("Unshelve") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the provider"), Result->Error.Contains(TEXT("provider cannot unshelve")));
			TestEqual(TEXT("Nothing was unshelved"), Scoped.GetFake().LastUnshelvedChangelistId, FString());
		});

		It(TEXT("Errors when the changelist has no shelved files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111") });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions no shelved files"), Result->Error.Contains(TEXT("has no shelved files")));
			TestEqual(TEXT("Nothing was unshelved"), Scoped.GetFake().LastUnshelvedChangelistId, FString());
		});

		It(TEXT("Errors without unshelving when a shelved loaded package has unsaved changes"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			UPackage* DirtyPackage = CreatePackage(TEXT("/Game/SourceControlUnshelveTest/DirtyPackage"));
			DirtyPackage->SetDirtyFlag(true);
			ON_SCOPE_EXIT
			{
				DirtyPackage->SetDirtyFlag(false);
				DirtyPackage->MarkAsGarbage();
			};
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = {
				FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(DirtyPackage->GetName(), FPackageName::GetAssetPackageExtension()))
			};
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions unsaved changes"), Result->Error.Contains(TEXT("the operation would discard unsaved changes")));
			TestEqual(TEXT("Nothing was unshelved"), Scoped.GetFake().LastUnshelvedChangelistId, FString());
		});

		It(TEXT("Includes the provider's error messages when the unshelve fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelveFile.txt")) };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			Scoped.GetFake().OperationsToFail = { FName("Unshelve") };
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions unshelve failure"), Result->Error.Contains(TEXT("failed to unshelve changelist 111")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 says no")));
		});

		It(TEXT("Includes the provider's info messages and how to recover when the unshelve fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelveFile.txt")) };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			Scoped.GetFake().OperationsToFail = { FName("Unshelve") };
			Scoped.GetFake().FailureInfoMessages = { INVTEXT("UnshelveFile.txt - can't unshelve (already opened for add)\n") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error includes the provider's info message"), Result->Error.Contains(TEXT("can't unshelve (already opened for add)\nA file")));
			TestTrue(TEXT("Error says how to recover"), Result->Error.Contains(TEXT("revert it first")));
			TestEqual(TEXT("Nothing was unshelved"), Scoped.GetFake().LastUnshelvedChangelistId, FString());
		});

		It(TEXT("Unshelves the shelved files into the changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelveFile.txt"));
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { File };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Unshelved changelist"), Scoped.GetFake().LastUnshelvedChangelistId, FString(TEXT("111")));
			TestEqual(TEXT("Unshelved the shelved files"), Scoped.GetFake().LastUnshelvedFiles, TArray<FString>{ File });
		});

		It(TEXT("Errors without unshelving when a shelved file is open for add in the changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString AddedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelveAddedFile.txt"));
			const FString OtherFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelveOtherFile.txt"));
			FFakeChangelistData Data{ TEXT("111") };
			Data.Files = { AddedFile };
			Data.ShelvedFiles = { AddedFile, OtherFile };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			FFakeSourceControlStateData AddedState;
			AddedState.bIsAdded = true;
			Scoped.GetFake().SetStateFor(AddedFile, MoveTemp(AddedState));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions open for add"), Result->Error.Contains(TEXT("these files are open for add")));
			TestTrue(TEXT("Error names the file open for add"), Result->Error.Contains(AddedFile));
			TestFalse(TEXT("Error does not name the other file"), Result->Error.Contains(OtherFile));
			TestEqual(TEXT("Nothing was unshelved"), Scoped.GetFake().LastUnshelvedChangelistId, FString());
		});

		It(TEXT("Errors without unshelving when a shelved file is open for add in another changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString AddedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelveAddedElsewhere.txt"));
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { AddedFile };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			FFakeSourceControlStateData AddedState;
			AddedState.bIsAdded = true;
			Scoped.GetFake().SetStateFor(AddedFile, MoveTemp(AddedState));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error names the file open for add"), Result->Error.Contains(AddedFile));
			TestEqual(TEXT("Nothing was unshelved"), Scoped.GetFake().LastUnshelvedChangelistId, FString());
		});

		It(TEXT("Errors with the provider's reason when the unshelve succeeds for only some files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelvePartialFile.txt"));
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { File };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			Scoped.GetFake().PartialSuccessErrorMessages.Add(TEXT("Unshelve"), { FText::FromString(TEXT("p4 skipped a file")) });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions unshelve failure"), Result->Error.Contains(TEXT("failed to unshelve changelist 111")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 skipped a file")));
		});

		It(TEXT("Unshelves when a shelved file is open for edit in the changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString EditedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelveEditedFile.txt"));
			FFakeChangelistData Data{ TEXT("111") };
			Data.Files = { EditedFile };
			Data.ShelvedFiles = { EditedFile };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			FFakeSourceControlStateData EditedState;
			EditedState.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(EditedFile, MoveTemp(EditedState));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Unshelved the shelved file"), Scoped.GetFake().LastUnshelvedFiles, TArray<FString>{ EditedFile });
		});

		It(TEXT("Says how to recover when the provider refuses a file open in the changelist without a reason"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString EditedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UnshelveEditedFile.txt"));
			FFakeChangelistData Data{ TEXT("111") };
			Data.Files = { EditedFile };
			Data.ShelvedFiles = { EditedFile };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			Scoped.GetFake().OperationsToFail = { FName("Unshelve") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::UnshelveChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions unshelve failure"), Result->Error.StartsWith(TEXT("failed to unshelve changelist 111\nA file")));
			TestTrue(TEXT("Error says how to recover"), Result->Error.Contains(TEXT("revert it first")));
			TestEqual(TEXT("Nothing was unshelved"), Scoped.GetFake().LastUnshelvedChangelistId, FString());
		});
	});

	Describe(TEXT("DeleteShelvedFiles"), [this]()
	{
		It(TEXT("Errors when the changelist identifier is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteShelvedFiles(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions identifier"), Result->Error.Contains(TEXT("identifier must not be empty")));
		});

		It(TEXT("Errors when the changelist does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteShelvedFiles(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing changelist"), Result->Error.Contains(TEXT("changelist does not exist")));
		});

		It(TEXT("Errors when the provider cannot delete shelved files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { TEXT("D:/Project/Content/ShelvedFile.uasset") };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			Scoped.GetFake().UnsupportedOperations = { FName("DeleteShelved") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteShelvedFiles(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the provider"), Result->Error.Contains(TEXT("provider cannot delete shelved files")));
			TestEqual(TEXT("Nothing was deleted"), Scoped.GetFake().LastDeletedShelvedChangelistId, FString());
		});

		It(TEXT("Errors when the changelist has no shelved files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111") });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteShelvedFiles(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions no shelved files"), Result->Error.Contains(TEXT("has no shelved files")));
			TestEqual(TEXT("Nothing was deleted"), Scoped.GetFake().LastDeletedShelvedChangelistId, FString());
		});

		It(TEXT("Includes the provider's error messages when the async operation fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { TEXT("D:/Project/Content/ShelvedFileA.uasset"), TEXT("D:/Project/Content/ShelvedFileB.uasset") };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			Scoped.GetFake().bAsyncOperationFails = true;
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteShelvedFiles(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions delete failure"), Result->Error.Contains(TEXT("failed to delete the shelved files of changelist 111")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 says no")));
		});

		It(TEXT("Errors with the provider's reason when the delete succeeds for only some files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { TEXT("D:/Project/Content/ShelvedFileA.uasset"), TEXT("D:/Project/Content/ShelvedFileB.uasset") };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			Scoped.GetFake().PartialSuccessErrorMessages.Add(TEXT("DeleteShelved"), { FText::FromString(TEXT("p4 skipped a file")) });
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteShelvedFiles(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions delete failure"), Result->Error.Contains(TEXT("failed to delete the shelved files of changelist 111")));
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 skipped a file")));
		});

		It(TEXT("Deletes every shelved file of the changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString FileA = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ShelvedFileA.txt"));
			const FString FileB = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ShelvedFileB.txt"));
			FFakeChangelistData Data{ TEXT("111") };
			Data.ShelvedFiles = { FileA, FileB };
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteShelvedFiles(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Deleted from changelist"), Scoped.GetFake().LastDeletedShelvedChangelistId, FString(TEXT("111")));
			TestEqual(TEXT("Deleted the shelved files by name"), Scoped.GetFake().LastDeletedShelvedFiles, TArray<FString>{ FileA, FileB });
		});
	});

	Describe(TEXT("ListSubmittedChangelists"), [this]()
	{
		It(TEXT("Errors when the length is not positive"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultStringArray> Result(USourceControlHelpers::ListSubmittedChangelists(TEXT(""), 0));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the length"), Result->Error.Contains(TEXT("length must be positive")));
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultStringArray> Result(USourceControlHelpers::ListSubmittedChangelists());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Returns the identifiers of the latest page by default"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().SubmittedChangelistIds = { TEXT("300"), TEXT("200"), TEXT("100") };
			TStrongObjectPtr<UAsyncFunctionResultStringArray> Result(USourceControlHelpers::ListSubmittedChangelists());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Returns the identifiers"), Result->Value, Scoped.GetFake().SubmittedChangelistIds);
			TestEqual(TEXT("Started from the latest"), Scoped.GetFake().LastSubmittedPaginationRevision, FString());
			TestEqual(TEXT("Asked for the default length"), Scoped.GetFake().LastSubmittedPaginationLimit, 100);
			TestEqual(TEXT("Listed without files"), Scoped.GetFake().LastSubmittedChangelistsFiles.Num(), 0);
		});

		It(TEXT("Lists the submitted changelists of the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultStringArray> Result(USourceControlHelpers::ListSubmittedChangelists(TEXT(""), 100, FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Listed the repository"), Scoped.GetFake().LastSubmittedChangelistsFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultStringArray> Result(
				USourceControlHelpers::ListSubmittedChangelists(TEXT(""), 100, FPaths::ProjectSavedDir() / TEXT("NoSuchSubmittedRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
		});

		It(TEXT("Passes the revision and length to the provider"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultStringArray> Result(USourceControlHelpers::ListSubmittedChangelists(TEXT("200"), 10));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Started from the revision"), Scoped.GetFake().LastSubmittedPaginationRevision, FString(TEXT("200")));
			TestEqual(TEXT("Asked for the length"), Scoped.GetFake().LastSubmittedPaginationLimit, 10);
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("GetSubmittedChangelists") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("server unreachable")) };
			TStrongObjectPtr<UAsyncFunctionResultStringArray> Result(USourceControlHelpers::ListSubmittedChangelists());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to list the submitted changelists")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("server unreachable")));
		});
	});

	Describe(TEXT("QueryChangelistDetails"), [this]()
	{
		It(TEXT("Errors when the revision is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryChangelistDetails(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the revision"), Result->Error.Contains(TEXT("revision must not be empty")));
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryChangelistDetails(TEXT("200")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(
				USourceControlHelpers::QueryChangelistDetails(TEXT("200"), FPaths::ProjectSavedDir() / TEXT("NoSuchDetailsRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
		});

		It(TEXT("Returns the details of the changelist in the repository of the project"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const TMap<FString, FString> Details = { { TEXT("id"), TEXT("200") }, { TEXT("message"), TEXT("Fixed the build") } };
			Scoped.GetFake().ChangelistDetailsResult = { Details };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryChangelistDetails(TEXT("200")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Returns the details"), Result->Value.OrderIndependentCompareEqual(Details));
			TestEqual(TEXT("Asked for the changelist"), Scoped.GetFake().LastChangelistDetailsNumber, FString(TEXT("200")));
			TestEqual(TEXT("Asked without files"), Scoped.GetFake().LastChangelistDetailsFiles.Num(), 0);
		});

		It(TEXT("Asks the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().ChangelistDetailsResult = { { { TEXT("id"), TEXT("200") } } };
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryChangelistDetails(TEXT("200"), FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Asked the repository"), Scoped.GetFake().LastChangelistDetailsFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Errors when the provider reports no details"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryChangelistDetails(TEXT("200")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the missing details"), Result->Error.Contains(TEXT("no details found for 200")));
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("GetChangelistDetails") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("no such changelist")) };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryChangelistDetails(TEXT("999")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to query the details of 999")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("no such changelist")));
		});
	});

	Describe(TEXT("Add"), [this]()
	{
		It(TEXT("Errors when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Add({}));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the files"), Result->Error.Contains(TEXT("at least one file required")));
			TestEqual(TEXT("Nothing added"), Scoped.GetFake().NumMarkForAdds, 0);
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Add(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AddFile.txt")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
			TestEqual(TEXT("Nothing added"), Scoped.GetFake().NumMarkForAdds, 0);
		});

		It(TEXT("Adds the given files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AddFile.txt"));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Add({ File }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Added once"), Scoped.GetFake().NumMarkForAdds, 1);
			TestEqual(TEXT("Added the file"), Scoped.GetFake().LastMarkedForAddFiles, TArray<FString>{ File });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("MarkForAdd") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("file is already tracked")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Add(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AddFile.txt")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to add the files")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("file is already tracked")));
		});
	});

	Describe(TEXT("CheckOut"), [this]()
	{
		It(TEXT("Errors when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CheckOut({}));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the files"), Result->Error.Contains(TEXT("at least one file required")));
			TestEqual(TEXT("Nothing checked out"), Scoped.GetFake().NumCheckOuts, 0);
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CheckOut(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("CheckOutFile.txt")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
			TestEqual(TEXT("Nothing checked out"), Scoped.GetFake().NumCheckOuts, 0);
		});

		It(TEXT("Checks out the given files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("CheckOutFile.txt"));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CheckOut({ File }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Checked out once"), Scoped.GetFake().NumCheckOuts, 1);
			TestEqual(TEXT("Checked out the file"), Scoped.GetFake().LastCheckedOutFiles, TArray<FString>{ File });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("CheckOut") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("file is checked out exclusively by another user")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CheckOut(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("CheckOutFile.txt")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to check out the files")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("file is checked out exclusively by another user")));
		});
	});

	Describe(TEXT("Resolve"), [this]()
	{
		It(TEXT("Errors when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Resolve({}));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the files"), Result->Error.Contains(TEXT("at least one file required")));
			TestEqual(TEXT("Nothing resolved"), Scoped.GetFake().NumResolves, 0);
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Resolve(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveMerged.verse")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
			TestEqual(TEXT("Nothing resolved"), Scoped.GetFake().NumResolves, 0);
		});

		It(TEXT("Marks the given files resolved"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveMerged.verse"));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Resolve({ File }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Resolved once"), Scoped.GetFake().NumResolves, 1);
			TestEqual(TEXT("Resolved the file"), Scoped.GetFake().LastResolvedFiles, TArray<FString>{ File });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("Resolve") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("file still has conflict markers")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Resolve(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveMerged.verse")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to mark the files resolved")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("file still has conflict markers")));
		});
	});

	Describe(TEXT("ResolveComplete"), [this]()
	{
		It(TEXT("Errors when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ResolveComplete({}));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the files"), Result->Error.Contains(TEXT("at least one file required")));
			TestEqual(TEXT("Nothing completed"), Scoped.GetFake().NumResolveCompletes, 0);
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ResolveComplete(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveComplete.verse")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
			TestEqual(TEXT("Nothing completed"), Scoped.GetFake().NumResolveCompletes, 0);
		});

		It(TEXT("Completes the resolution for the given files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveComplete.verse"));
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ResolveComplete({ File.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Completed once"), Scoped.GetFake().NumResolveCompletes, 1);
			TestEqual(TEXT("Completed for the file"), Scoped.GetFake().LastResolveCompleteFiles, TArray<FString>{ File });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("ResolveComplete") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("conflicts remain")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::ResolveComplete(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveComplete.verse")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to complete the resolution of the conflicts")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("conflicts remain")));
		});
	});

	Describe(TEXT("CreateBranch"), [this]()
	{
		It(TEXT("Errors when the branch name is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CreateBranch(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the branch name"), Result->Error.Contains(TEXT("branch name must not be empty")));
			TestEqual(TEXT("Nothing created"), Scoped.GetFake().NumBranchCreates, 0);
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CreateBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::CreateBranch(TEXT("Feature"), FPaths::ProjectSavedDir() / TEXT("NoSuchCreateBranchRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
			TestEqual(TEXT("Nothing created"), Scoped.GetFake().NumBranchCreates, 0);
		});

		It(TEXT("Creates the branch in the repository of the project"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CreateBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Created once"), Scoped.GetFake().NumBranchCreates, 1);
			TestEqual(TEXT("Created the branch"), Scoped.GetFake().LastCreatedBranchName, FString(TEXT("Feature")));
			TestEqual(TEXT("Created without files"), Scoped.GetFake().LastBranchCreateFiles.Num(), 0);
		});

		It(TEXT("Creates the branch in the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CreateBranch(TEXT("Feature"), FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Created in the repository"), Scoped.GetFake().LastBranchCreateFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchCreate") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("pending changes")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::CreateBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to create the branch")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("pending changes")));
		});
	});

	Describe(TEXT("DeleteBranch"), [this]()
	{
		It(TEXT("Errors when the branch is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteBranch(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the branch"), Result->Error.Contains(TEXT("branch must not be empty")));
			TestEqual(TEXT("Nothing deleted"), Scoped.GetFake().NumBranchDeletes, 0);
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::DeleteBranch(TEXT("Feature"), FPaths::ProjectSavedDir() / TEXT("NoSuchDeleteBranchRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
			TestEqual(TEXT("Nothing deleted"), Scoped.GetFake().NumBranchDeletes, 0);
		});

		It(TEXT("Deletes the branch in the repository of the project"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Deleted once"), Scoped.GetFake().NumBranchDeletes, 1);
			TestEqual(TEXT("Deleted the branch"), Scoped.GetFake().LastDeletedBranch, FString(TEXT("Feature")));
			TestEqual(TEXT("Deleted without files"), Scoped.GetFake().LastBranchDeleteFiles.Num(), 0);
		});

		It(TEXT("Deletes the branch in the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteBranch(TEXT("Feature"), FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Deleted in the repository"), Scoped.GetFake().LastBranchDeleteFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchDelete") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("cannot delete the current branch")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::DeleteBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to delete the branch")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("cannot delete the current branch")));
		});
	});

	Describe(TEXT("RestoreBranch"), [this]()
	{
		It(TEXT("Errors when the branch is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::RestoreBranch(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the branch"), Result->Error.Contains(TEXT("branch must not be empty")));
			TestEqual(TEXT("Nothing restored"), Scoped.GetFake().NumBranchRestores, 0);
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::RestoreBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::RestoreBranch(TEXT("Feature"), FPaths::ProjectSavedDir() / TEXT("NoSuchRestoreBranchRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
			TestEqual(TEXT("Nothing restored"), Scoped.GetFake().NumBranchRestores, 0);
		});

		It(TEXT("Restores the branch in the repository of the project"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::RestoreBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Restored once"), Scoped.GetFake().NumBranchRestores, 1);
			TestEqual(TEXT("Restored the branch"), Scoped.GetFake().LastRestoredBranch, FString(TEXT("Feature")));
			TestEqual(TEXT("Restored without files"), Scoped.GetFake().LastBranchRestoreFiles.Num(), 0);
		});

		It(TEXT("Restores the branch in the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::RestoreBranch(TEXT("Feature"), FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Restored in the repository"), Scoped.GetFake().LastBranchRestoreFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchRestore") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("branch was not deleted")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::RestoreBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to restore the branch")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("branch was not deleted")));
		});
	});

	Describe(TEXT("PushBranch"), [this]()
	{
		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::PushBranch(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(
				USourceControlHelpers::PushBranch(TEXT(""), FPaths::ProjectSavedDir() / TEXT("NoSuchPushRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
			TestEqual(TEXT("Nothing pushed"), Scoped.GetFake().NumBranchPushes, 0);
		});

		It(TEXT("Pushes the current branch without a repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::PushBranch(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Pushed once"), Scoped.GetFake().NumBranchPushes, 1);
			TestEqual(TEXT("Pushed the current branch"), Scoped.GetFake().LastPushedBranch, FString());
			TestEqual(TEXT("Pushed without files"), Scoped.GetFake().LastBranchPushFiles.Num(), 0);
		});

		It(TEXT("Pushes the given branch of the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::PushBranch(TEXT("Feature"), FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Pushed the branch"), Scoped.GetFake().LastPushedBranch, FString(TEXT("Feature")));
			TestEqual(TEXT("Pushed the repository"), Scoped.GetFake().LastBranchPushFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchPush") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("remote rejected the push")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::PushBranch(TEXT("Feature")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to push the branch")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("remote rejected the push")));
		});
	});

	Describe(TEXT("ListBranches"), [this]()
	{
		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::ListBranches());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(
				USourceControlHelpers::ListBranches(FPaths::ProjectSavedDir() / TEXT("NoSuchListRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
		});

		It(TEXT("Returns the branch names by id for the repository of the project"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().BranchListResult = { { TEXT("id-main"), TEXT("Main") }, { TEXT("id-feature"), TEXT("Feature") } };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::ListBranches());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Returns the branches"), Result->Value.OrderIndependentCompareEqual(Scoped.GetFake().BranchListResult));
			TestEqual(TEXT("Listed without files"), Scoped.GetFake().LastBranchListFiles.Num(), 0);
		});

		It(TEXT("Lists the branches of the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::ListBranches(FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Listed the repository"), Scoped.GetFake().LastBranchListFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchList") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("server unreachable")) };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::ListBranches());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to list the branches")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("server unreachable")));
		});
	});

	Describe(TEXT("QueryBranch"), [this]()
	{
		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryBranch());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(
				USourceControlHelpers::QueryBranch(TEXT("Feature"), FPaths::ProjectSavedDir() / TEXT("NoSuchQueryRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
		});

		It(TEXT("Returns the details of the current branch of the repository of the project"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().BranchInfoResult = { { TEXT("Name"), TEXT("Main") }, { TEXT("Head"), TEXT("42") } };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryBranch());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Returns the details"), Result->Value.OrderIndependentCompareEqual(Scoped.GetFake().BranchInfoResult));
			TestEqual(TEXT("Queried the current branch"), Scoped.GetFake().LastQueriedBranch, FString());
			TestEqual(TEXT("Queried without files"), Scoped.GetFake().LastBranchInfoFiles.Num(), 0);
		});

		It(TEXT("Queries the given branch in the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryBranch(TEXT("Feature"), FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Queried the branch"), Scoped.GetFake().LastQueriedBranch, FString(TEXT("Feature")));
			TestEqual(TEXT("Queried the repository"), Scoped.GetFake().LastBranchInfoFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Errors with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchInfo") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("no such branch")) };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryBranch(TEXT("Missing")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to query the branch")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("no such branch")));
		});
	});

	Describe(TEXT("During a package write"), [this]()
	{
		It(TEXT("Lists branches, queries a branch and lists submitted changelists without looking objects up"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().BranchListResult = { { TEXT("id-main"), TEXT("Main") } };
			Scoped.GetFake().BranchInfoResult = { { TEXT("Name"), TEXT("Main") } };
			Scoped.GetFake().SubmittedChangelistIds = { TEXT("200"), TEXT("100") };

			FScopedPackageSave PackageSave;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Branches(USourceControlHelpers::ListBranches());
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Branch(USourceControlHelpers::QueryBranch());
			TStrongObjectPtr<UAsyncFunctionResultStringArray> Changelists(USourceControlHelpers::ListSubmittedChangelists());

			TestTrue(TEXT("ListBranches completed"), Branches->bIsComplete);
			TestEqual(TEXT("ListBranches error"), Branches->Error, FString());
			TestTrue(TEXT("ListBranches returns the canned branches"), Branches->Value.OrderIndependentCompareEqual(Scoped.GetFake().BranchListResult));
			TestTrue(TEXT("QueryBranch completed"), Branch->bIsComplete);
			TestEqual(TEXT("QueryBranch error"), Branch->Error, FString());
			TestTrue(TEXT("QueryBranch returns the canned details"), Branch->Value.OrderIndependentCompareEqual(Scoped.GetFake().BranchInfoResult));
			TestTrue(TEXT("ListSubmittedChangelists completed"), Changelists->bIsComplete);
			TestEqual(TEXT("ListSubmittedChangelists error"), Changelists->Error, FString());
			TestEqual(TEXT("ListSubmittedChangelists returns the canned identifiers"), Changelists->Value, Scoped.GetFake().SubmittedChangelistIds);
		});

		It(TEXT("Refuses to load or validate with a retryable error"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}

			FScopedFakeSourceControl Scoped;
			FScopedFakeChangelistValidation Validation(EDataValidationResult::Valid);
			Scoped.GetFake().AddChangelist({ TEXT("12345"), TEXT("desc") });
			FFakeSourceControlStateData StateData;
			FFakeAssetRevisionData Revision;
			Revision.MockGetFilePath = LocalPath;
			StateData.History.Add(MoveTemp(Revision));
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));

			FScopedPackageSave PackageSave;
			FString LoadedPath;
			const FString RaisedError = CaptureRaisedErrors([&LoadedPath, &LocalPath]()
			{
				LoadedPath = USourceControlHelpers::LoadAssetFromFile(LocalPath, FString());
			});
			TStrongObjectPtr<UAsyncFunctionResultString> Revisions(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("")));
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Validated(USourceControlHelpers::ValidateChangelist(TEXT("12345")));

			TestTrue(TEXT("LoadAssetFromFile raises the retry text"),
				RaisedError.Contains(TEXT("cannot be loaded while a package is saving or garbage collection is running")));
			TestEqual(TEXT("LoadAssetFromFile returns nothing"), LoadedPath, FString());
			TestTrue(TEXT("LoadAssetRevision completed"), Revisions->bIsComplete);
			TestTrue(TEXT("LoadAssetRevision errors with the retry text"),
				Revisions->Error.Contains(TEXT("cannot be loaded while a package is saving or garbage collection is running")));
			TestEqual(TEXT("LoadAssetRevision returns nothing"), Revisions->Value, FString());
			TestTrue(TEXT("ValidateChangelist completed"), Validated->bIsComplete);
			// The changelist refresh refuses first, before validation is reached.
			TestTrue(TEXT("ValidateChangelist errors with the retry text"),
				Validated->Error.Contains(TEXT("cannot be refreshed while a package is saving or garbage collection is running")));
			TestEqual(TEXT("ValidateChangelist did not run the validator"), Validation.ValidatedChangelistIds.Num(), 0);
		});

		It(TEXT("Refuses to create a changelist with files with a retryable error"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			FFakeSourceControlStateData Seed;
			Seed.Filename = LocalPath;
			Seed.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(Seed));
			Scoped.GetFake().NextChangelistIdentifier = TEXT("987654");

			FScopedPackageSave PackageSave;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::CreateChangelist({ TestAssetPath }, TEXT("desc")));

			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Errors with the retry text"),
				Result->Error.Contains(TEXT("cannot be refreshed while a package is saving or garbage collection is running")));
			TestEqual(TEXT("Returns no changelist"), Result->Value, FString());
			TestEqual(TEXT("No files moved"), Scoped.GetFake().LastMovedChangelistId, FString());
		});
	});

	Describe(TEXT("QueryStates"), [this]()
	{
		It(TEXT("Errors when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> Result(USourceControlHelpers::QueryStates({}));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the files"), Result->Error.Contains(TEXT("at least one file required")));
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> Result(USourceControlHelpers::QueryStates(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryStatesFile.txt")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when the status update fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("UpdateStatus") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("server unreachable")) };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> Result(USourceControlHelpers::QueryStates(
				{ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryStatesFile.txt")) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the status update"), Result->Error.Contains(TEXT("failed to update the status of the files")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("server unreachable")));
		});

		It(TEXT("Returns one state per file with its absolute path and flags"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString CheckedOutFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryStatesCheckedOut.txt"));
			const FString LockedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryStatesLocked.txt"));
			FFakeSourceControlStateData CheckedOut;
			CheckedOut.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(CheckedOutFile, MoveTemp(CheckedOut));
			FFakeSourceControlStateData Locked;
			Locked.bIsCheckedOutOther = true;
			Locked.CheckedOutOther = TEXT("someone.else");
			Scoped.GetFake().SetStateFor(LockedFile, MoveTemp(Locked));

			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> Result(USourceControlHelpers::QueryStates(
				{ CheckedOutFile.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()), LockedFile }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			if (TestEqual(TEXT("One state per file"), Result->Value.Num(), 2))
			{
				TestEqual(TEXT("First state is the checked out file"), Result->Value[0].Filename, CheckedOutFile);
				TestTrue(TEXT("First state is valid"), Result->Value[0].bIsValid);
				TestTrue(TEXT("First state is checked out"), Result->Value[0].bIsCheckedOut);
				TestEqual(TEXT("Second state is the locked file"), Result->Value[1].Filename, LockedFile);
				TestTrue(TEXT("Second state is checked out by another user"), Result->Value[1].bIsCheckedOutOther);
				TestEqual(TEXT("Second state names the other user"), Result->Value[1].CheckedOutOther, FString(TEXT("someone.else")));
			}
			TestTrue(TEXT("Refreshed the modified state"), Scoped.GetFake().bLastUpdateStatusRequestedModifiedState);
		});

		It(TEXT("Resolves the package name, object path and export text path of an asset to the same file"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString PackageName = TEXT("/Game/SourceControlQueryStatesTest/PathForms");
			const FString ObjectPath = PackageName + TEXT(".PathForms");
			FString AssetFile = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension()));
			FPaths::NormalizeFilename(AssetFile);

			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> Result(USourceControlHelpers::QueryStates(
				{ PackageName, ObjectPath, FString::Printf(TEXT("WidgetBlueprint'%s'"), *ObjectPath) }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			if (TestEqual(TEXT("One state per path"), Result->Value.Num(), 3))
			{
				TestEqual(TEXT("Package name resolves to the asset file"), Result->Value[0].Filename, AssetFile);
				TestEqual(TEXT("Object path resolves to the asset file"), Result->Value[1].Filename, AssetFile);
				TestEqual(TEXT("Export text path resolves to the asset file"), Result->Value[2].Filename, AssetFile);
			}
		});

		It(TEXT("Keeps a rooted file with an extension as a file path rather than an asset path"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString RootedFile = TEXT("/Game/SourceControlQueryStatesTest/PathForms.ini");
			FString ExpectedFile = FPaths::ConvertRelativePathToFull(RootedFile);
			FPaths::NormalizeFilename(ExpectedFile);

			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> Result(USourceControlHelpers::QueryStates({ RootedFile }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			if (TestEqual(TEXT("One state"), Result->Value.Num(), 1))
			{
				TestEqual(TEXT("Resolves to the rooted file"), Result->Value[0].Filename, ExpectedFile);
			}
		});

		It(TEXT("Does not resolve a subobject path to the package that owns its outer"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString PackageName = TEXT("/Game/SourceControlQueryStatesTest/PathForms");
			FString AssetFile = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension()));
			FPaths::NormalizeFilename(AssetFile);

			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> Result(
				USourceControlHelpers::QueryStates({ PackageName + TEXT(".PathForms:PersistentLevel.Actor") }));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			if (Result->Value.Num() == 1)
			{
				TestNotEqual(TEXT("Does not resolve to the package file"), Result->Value[0].Filename, AssetFile);
			}
		});
	});

	Describe(TEXT("QueryProvider"), [this]()
	{
		It(TEXT("Returns the status of the project by key name and leaves out the keys the provider does not report"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().StatusResult = {
				{ ISourceControlProvider::EStatus::Branch, TEXT("Main") },
				{ ISourceControlProvider::EStatus::WorkspacePath, TEXT("D:/Workspace") } };

			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryProvider());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			const TMap<FString, FString> Expected = {
				{ TEXT("Enabled"), TEXT("Yes") },
				{ TEXT("Connected"), TEXT("Yes") },
				{ TEXT("Branch"), TEXT("Main") },
				{ TEXT("WorkspacePath"), TEXT("D:/Workspace") } };
			TestTrue(TEXT("Returns the reported keys by name"), Result->Value.OrderIndependentCompareEqual(Expected));
		});

		It(TEXT("Asks the provider for the status of the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(USourceControlHelpers::QueryProvider(FPaths::ProjectDir()));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Asked for the repository"), Scoped.GetFake().LastStatusPath, Repository);
		});

		It(TEXT("Errors when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Result(
				USourceControlHelpers::QueryProvider(FPaths::ProjectSavedDir() / TEXT("NoSuchStatusRepository")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the repository"), Result->Error.Contains(TEXT("repository directory does not exist")));
		});
	});

	Describe(TEXT("Connect"), [this]()
	{
		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Connect());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"), Result->Error.Contains(SourceControlOffAction));
			TestEqual(TEXT("Nothing connected"), Scoped.GetFake().NumConnects, 0);
		});

		It(TEXT("Reconnects every repository when the connection was lost, without dirtying packages"), [this]()
		{
			auto CountDirtyPackages = []()
			{
				int32 NumDirty = 0;
				for (TObjectIterator<UPackage> It; It; ++It)
				{
					if (It->IsDirty())
					{
						++NumDirty;
					}
				}
				return NumDirty;
			};

			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsAvailable = false;
			const int32 NumDirtyBefore = CountDirtyPackages();
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Connect());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Connected once"), Scoped.GetFake().NumConnects, 1);
			TestEqual(TEXT("Connected without files"), Scoped.GetFake().LastConnectFiles.Num(), 0);
			TestTrue(TEXT("Available again"), Scoped.GetFake().IsAvailable());
			TestEqual(TEXT("No package became dirty"), CountDirtyPackages(), NumDirtyBefore);
		});

		It(TEXT("Errors when source control stays unavailable after the connect"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsAvailable = false;
			Scoped.GetFake().bConnectRestoresAvailability = false;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Connect());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says it is still unavailable"), Result->Error.Contains(TEXT("source control is still unavailable")));
			TestEqual(TEXT("Connected once"), Scoped.GetFake().NumConnects, 1);
		});

		It(TEXT("Errors with the provider's reason when the connect fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsAvailable = false;
			Scoped.GetFake().OperationsToFail = { FName("Connect") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("Store overloaded, slow down")) };
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Connect());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the operation"), Result->Error.Contains(TEXT("failed to connect to source control")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("Store overloaded, slow down")));
			TestFalse(TEXT("Still unavailable"), Scoped.GetFake().IsAvailable());
		});
	});

	Describe(TEXT("QueryHistory"), [this]()
	{
		It(TEXT("Errors when the file is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(USourceControlHelpers::QueryHistory(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the file"), Result->Error.Contains(TEXT("file must not be empty")));
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(USourceControlHelpers::QueryHistory(
				FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryHistory.verse"))));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Returns the revisions of a file that is not an asset, newest first"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryHistory.verse"));
			FFakeSourceControlStateData State;
			FFakeAssetRevisionData Latest;
			Latest.Revision = TEXT("2");
			Latest.Changelist = 200;
			Latest.UserName = TEXT("someone");
			Latest.Description = TEXT("Second change");
			Latest.Action = TEXT("edit");
			FFakeAssetRevisionData Older;
			Older.Revision = TEXT("1");
			Older.Changelist = 100;
			Older.Description = TEXT("First change");
			Older.Action = TEXT("add");
			State.History = { Latest, Older };
			Scoped.GetFake().SetStateFor(File, MoveTemp(State));

			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(USourceControlHelpers::QueryHistory(File));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			if (TestEqual(TEXT("Both revisions"), Result->Value.Num(), 2))
			{
				TestEqual(TEXT("Newest revision first"), Result->Value[0].Revision, FString(TEXT("2")));
				TestEqual(TEXT("Newest changelist"), Result->Value[0].Changelist, 200);
				TestEqual(TEXT("Newest user"), Result->Value[0].UserName, FString(TEXT("someone")));
				TestEqual(TEXT("Newest description"), Result->Value[0].Description, FString(TEXT("Second change")));
				TestEqual(TEXT("Newest action"), Result->Value[0].Action, FString(TEXT("edit")));
				TestEqual(TEXT("Oldest revision last"), Result->Value[1].Revision, FString(TEXT("1")));
			}
		});

		It(TEXT("Returns no revisions for a file without history"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryHistoryUntracked.verse"));
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(USourceControlHelpers::QueryHistory(File));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("No revisions"), Result->Value.Num(), 0);
		});

		It(TEXT("Errors when the provider has no state for the file"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryHistoryUnknown.verse"));
			FFakeSourceControlStateData State;
			State.bIsUnknown = true;
			Scoped.GetFake().SetStateFor(File, MoveTemp(State));

			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(USourceControlHelpers::QueryHistory(File));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the state"), Result->Error.Contains(TEXT("failed to read the state of")));
		});

		It(TEXT("Errors with the provider's reason when the history cannot be queried"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("UpdateStatus") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("server unreachable")) };
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Result(USourceControlHelpers::QueryHistory(
				FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("QueryHistory.verse"))));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the history"), Result->Error.Contains(TEXT("failed to query the history of")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("server unreachable")));
		});
	});

	Describe(TEXT("Download"), [this]()
	{
		// Seeds a file with two revisions, newest first, that download to distinct temporary files.
		auto SeedHistory = [](FScopedFakeSourceControl& Scoped)
		{
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DownloadFile.txt"));
			FFakeSourceControlStateData State;
			FFakeAssetRevisionData Latest;
			Latest.Revision = TEXT("2");
			Latest.MockGetFilePath = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DownloadFile#2.txt"));
			FFakeAssetRevisionData Older;
			Older.Revision = TEXT("1");
			Older.MockGetFilePath = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DownloadFile#1.txt"));
			State.History = { Latest, Older };
			Scoped.GetFake().SetStateFor(File, MoveTemp(State));
			return File;
		};

		It(TEXT("Errors when the file is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::Download(TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the file"), Result->Error.Contains(TEXT("file must not be empty")));
		});

		It(TEXT("Errors when source control is off"), [this, SeedHistory]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = SeedHistory(Scoped);
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::Download(File));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors without downloading when the destination already exists"), [this, SeedHistory]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = SeedHistory(Scoped);
			const FString Destination = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DownloadExisting.txt"));
			FFileHelper::SaveStringToFile(TEXT("old"), *Destination);
			ON_SCOPE_EXIT
			{
				IFileManager::Get().Delete(*Destination);
			};

			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::Download(File, TEXT(""), Destination));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the destination"), Result->Error.Contains(TEXT("the destination already exists")));
			FString Contents;
			FFileHelper::LoadFileToString(Contents, *Destination);
			TestEqual(TEXT("Destination is untouched"), Contents, FString(TEXT("old")));
		});

		It(TEXT("Downloads the latest revision to a temporary file"), [this, SeedHistory]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = SeedHistory(Scoped);
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::Download(File));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Returns the downloaded latest revision"), Result->Value,
				FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DownloadFile#2.txt")));
		});

		It(TEXT("Downloads the given revision to the given destination"), [this, SeedHistory]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = SeedHistory(Scoped);
			const FString Destination = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DownloadTarget/DownloadFile.txt"));
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::Download(File, TEXT("1"), Destination.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator())));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Returns the destination with forward slashes"), Result->Value, Destination);
		});

		It(TEXT("Errors when the file has no history"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DownloadUntracked.txt"));
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::Download(File));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the revision"), Result->Error.Contains(TEXT("revision 'latest' not found in the history of")));
		});

		It(TEXT("Errors when the revision is not in the history"), [this, SeedHistory]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = SeedHistory(Scoped);
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::Download(File, TEXT("99")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the revision"), Result->Error.Contains(TEXT("revision '99' not found in the history of")));
		});

		It(TEXT("Errors with the provider's reason when the history cannot be queried"), [this, SeedHistory]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = SeedHistory(Scoped);
			Scoped.GetFake().OperationsToFail = { FName("UpdateStatus") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("server unreachable")) };
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::Download(File));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the history"), Result->Error.Contains(TEXT("failed to query the history of")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("server unreachable")));
		});
	});

	Describe(TEXT("ValidateChanges"), [this]()
	{
		// Seeds a changed file and an unchanged one under the content directory; only the changed one is a pending change.
		auto SeedChanges = [](FScopedFakeSourceControl& Scoped)
		{
			FFakeSourceControlStateData Submittable;
			Submittable.bIsCheckedOut = true;
			Submittable.bCanCheckIn = true;
			const FString ChangedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / TEXT("ValidateChangesChanged.txt"));
			Scoped.GetFake().SetStateFor(ChangedFile, MoveTemp(Submittable));
			Scoped.GetFake().SetStateFor(FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / TEXT("ValidateChangesUnchanged.txt")), FFakeSourceControlStateData());
			return ChangedFile;
		};

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(USourceControlHelpers::ValidateChanges());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Validates the pending changes silently and returns the verdict"), [this, SeedChanges]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			const FString ChangedFile = SeedChanges(Scoped);
			FScopedFakeFilesValidation Validation(EDataValidationResult::Invalid,
				{ FText::FromString(TEXT("missing reference")) }, { FText::FromString(TEXT("large texture")) });

			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(USourceControlHelpers::ValidateChanges());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Verdict is Invalid"), Result->Value.Verdict == EDataValidationResult::Invalid);
			TestEqual(TEXT("Returns the errors"), Result->Value.Errors, TArray<FString>{ TEXT("missing reference") });
			TestEqual(TEXT("Returns the warnings"), Result->Value.Warnings, TArray<FString>{ TEXT("large texture") });
			TestEqual(TEXT("Validated only the pending change"), Validation.ValidatedFiles, TArray<FString>{ ChangedFile });
			TestTrue(TEXT("Asked for a silent run"), Validation.bLastValidationWasSilent);
		});

		It(TEXT("Errors when there is nothing to validate"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			FScopedFakeFilesValidation Validation(EDataValidationResult::Valid);
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(USourceControlHelpers::ValidateChanges());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions no changes"), Result->Error.Contains(TEXT("there are no changes to validate")));
		});

		It(TEXT("Errors when no files validator is registered"), [this, SeedChanges]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			SeedChanges(Scoped);
			FScopedFakeFilesValidation NoValidation;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(USourceControlHelpers::ValidateChanges());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the validator"), Result->Error.Contains(TEXT("no files validator is registered")));
		});

		It(TEXT("Errors with the provider's reason when the status update fails"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("UpdateStatus") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("server unreachable")) };
			FScopedFakeFilesValidation Validation(EDataValidationResult::Valid);
			TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation> Result(USourceControlHelpers::ValidateChanges());
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the status update"), Result->Error.Contains(TEXT("failed to update the status of the source control locations")));
			TestTrue(TEXT("Error has the provider's reason"), Result->Error.Contains(TEXT("server unreachable")));
		});
	});

	Describe(TEXT("SubmitChanges"), [this]()
	{
		// The editor may already have a real Submit Tool bound to the submit override. Swap in
		// the test's delegate (or none) for each test and restore the original afterwards.
		BeforeEach([this]()
		{
			SavedSubmitOverride = ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate;
			ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate.Unbind();
			SubmitOverrideCalls.Reset();
			SubmitOverrideReply = FSubmitOverrideReply::Handled;
		});

		AfterEach([this]()
		{
			ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate = SavedSubmitOverride;
		});

		auto BindSubmitOverride = [this]()
		{
			ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate.BindLambda(
				[this](const SSubmitOverrideParameters& Parameters)
				{
					SubmitOverrideCalls.Add(Parameters);
					return SubmitOverrideReply;
				});
		};

		auto SeedSubmittableFile = [](FScopedFakeSourceControl& Scoped)
		{
			FFakeSourceControlStateData Submittable;
			Submittable.bIsCheckedOut = true;
			Submittable.bCanCheckIn = true;
			const FString ChangedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / TEXT("SubmitChangesChanged.txt"));
			Scoped.GetFake().SetStateFor(ChangedFile, MoveTemp(Submittable));
			return ChangedFile;
		};

		It(TEXT("Raises when description is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("description must not be empty"), []()
			{
				USourceControlHelpers::SubmitChanges(TEXT(""));
			});
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::SubmitChanges(TEXT("desc"));
			});
		});

		It(TEXT("Raises when the status update fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("UpdateStatus") };
			ExpectRaised(TEXT("failed to update the status of the source control locations"), []()
			{
				USourceControlHelpers::SubmitChanges(TEXT("desc"));
			});
			TestEqual(TEXT("Nothing submitted"), Scoped.GetFake().LastSubmittedFiles.Num(), 0);
		});

		It(TEXT("Raises when there is nothing to submit"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString UnchangedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / TEXT("SubmitChangesUnchanged.txt"));
			Scoped.GetFake().SetStateFor(UnchangedFile, FFakeSourceControlStateData());
			ExpectRaised(TEXT("there are no changes to submit"), []()
			{
				USourceControlHelpers::SubmitChanges(TEXT("desc"));
			});
			TestEqual(TEXT("Nothing submitted"), Scoped.GetFake().LastSubmittedFiles.Num(), 0);
		});

		It(TEXT("Submits the files under the source control locations that can be checked in, without a changelist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FFakeSourceControlStateData Submittable;
			Submittable.bIsCheckedOut = true;
			Submittable.bCanCheckIn = true;
			const FString ChangedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / TEXT("SubmitChangesChanged.txt"));
			const FString OutsideFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("SubmitChangesOutside.txt"));
			const FString UnchangedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / TEXT("SubmitChangesUnchanged.txt"));
			Scoped.GetFake().SetStateFor(ChangedFile, Submittable);
			Scoped.GetFake().SetStateFor(OutsideFile, Submittable);
			Scoped.GetFake().SetStateFor(UnchangedFile, FFakeSourceControlStateData());

			FString Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::SubmitChanges(TEXT("desc"));
			});
			TestEqual(TEXT("Submitted only the changed file under the locations"), Scoped.GetFake().LastSubmittedFiles, TArray<FString>{ ChangedFile });
			TestEqual(TEXT("Submitted without a changelist"), Scoped.GetFake().LastSubmittedChangelistId, FString());
			// Virtualization may append tags to the description.
			TestTrue(TEXT("Submitted with the description"), Scoped.GetFake().LastSubmittedDescription.StartsWith(TEXT("desc")));
			TestTrue(TEXT("Reports the submit"), Result.StartsWith(TEXT("Submitted the changes")));
		});

		It(TEXT("Raises with the provider's reason when the check in fails"), [this, SeedSubmittableFile]()
		{
			FScopedFakeSourceControl Scoped;
			SeedSubmittableFile(Scoped);
			Scoped.GetFake().OperationsToFail = { FName("CheckIn") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("server rejected the submit")) };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::SubmitChanges(TEXT("desc"));
			});
			TestTrue(TEXT("Raises that the submit failed"), Raised.Contains(TEXT("failed to submit the changes")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("server rejected the submit")));
		});

		It(TEXT("Invokes the Submit Tool with the files and description instead of submitting"), [this, BindSubmitOverride, SeedSubmittableFile]()
		{
			FScopedFakeSourceControl Scoped;
			const FString ChangedFile = SeedSubmittableFile(Scoped);
			BindSubmitOverride();

			FString Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::SubmitChanges(TEXT("desc"));
			});
			TestTrue(TEXT("Reports the Submit Tool"), Result.StartsWith(TEXT("Invoked the Submit Tool")));
			if (TestEqual(TEXT("Submit override called once"), SubmitOverrideCalls.Num(), 1))
			{
				TestTrue(TEXT("Override got a file list"), SubmitOverrideCalls[0].ToSubmit.HasSubtype<TArray<FString>>());
				if (SubmitOverrideCalls[0].ToSubmit.HasSubtype<TArray<FString>>())
				{
					TestEqual(TEXT("Override got the files"), SubmitOverrideCalls[0].ToSubmit.GetSubtype<TArray<FString>>(), TArray<FString>{ ChangedFile });
				}
				TestEqual(TEXT("Override got the description"), SubmitOverrideCalls[0].Description, FString(TEXT("desc")));
			}
			TestEqual(TEXT("Nothing checked in"), Scoped.GetFake().LastSubmittedFiles.Num(), 0);
		});

		It(TEXT("Raises when the Submit Tool fails to start"), [this, BindSubmitOverride, SeedSubmittableFile]()
		{
			FScopedFakeSourceControl Scoped;
			SeedSubmittableFile(Scoped);
			BindSubmitOverride();
			SubmitOverrideReply = FSubmitOverrideReply::Error;

			ExpectRaised(TEXT("the Submit Tool failed to start"), []()
			{
				USourceControlHelpers::SubmitChanges(TEXT("desc"));
			});
			TestEqual(TEXT("Nothing checked in"), Scoped.GetFake().LastSubmittedFiles.Num(), 0);
		});

		It(TEXT("Submits directly when the Submit Tool does not support the provider"), [this, BindSubmitOverride, SeedSubmittableFile]()
		{
			FScopedFakeSourceControl Scoped;
			const FString ChangedFile = SeedSubmittableFile(Scoped);
			BindSubmitOverride();
			SubmitOverrideReply = FSubmitOverrideReply::ProviderNotSupported;

			ExpectNoneRaised([]()
			{
				USourceControlHelpers::SubmitChanges(TEXT("desc"));
			});
			TestEqual(TEXT("Submit override called once"), SubmitOverrideCalls.Num(), 1);
			TestEqual(TEXT("Checked in the file"), Scoped.GetFake().LastSubmittedFiles, TArray<FString>{ ChangedFile });
		});
	});
#endif

	Describe(TEXT("QueryFileState"), [this]()
	{
		It(TEXT("Reports an invalid state instead of the cached one when the refresh fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}
			FFakeSourceControlStateData StateData;
			StateData.Filename = LocalPath;
			StateData.bIsCheckedOutOther = true;
			StateData.CheckedOutOther = TEXT("alice");
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));
			Scoped.GetFake().bSyncOperationFails = true;

			const FSourceControlState State = USourceControlHelpers::QueryFileState(LocalPath, /*bSilent=*/true);

			TestFalse(TEXT("bIsValid"), State.bIsValid);
			TestFalse(TEXT("Cached checked-out-by-other is not reported"), State.bIsCheckedOutOther);
			TestFalse(TEXT("Filename is set"), State.Filename.IsEmpty());
		});

		It(TEXT("Reports the provider's message when the refresh fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			Scoped.GetFake().bSyncOperationFails = true;

			const FSourceControlState State = USourceControlHelpers::QueryFileState(LocalPath, /*bSilent=*/true);

			TestFalse(TEXT("bIsValid"), State.bIsValid);
			TestTrue(TEXT("Last error includes the provider's message"),
				USourceControlHelpers::LastErrorMsg().ToString().Contains(TEXT("p4 says no")));
		});
	});

	Describe(TEXT("CheckOutFile"), [this]()
	{
		It(TEXT("Points to provider settings when revision control is disabled"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TestFalse(TEXT("Check out fails"), USourceControlHelpers::CheckOutFile(TestAssetPath, /*bSilent=*/true));
			TestTrue(TEXT("Last error points to provider settings"),
				FTextInspector::GetSourceStringRef(USourceControlHelpers::LastErrorMsg()).Contains(SourceControlOffAction));
			TestEqual(TEXT("Nothing checked out"), Scoped.GetFake().NumCheckOuts, 0);
		});
	});

	Describe(TEXT("GetAssetSourceControlState"), [this]()
	{
		It(TEXT("Reports a clean tracked asset as editable and source-controlled"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			FSourceControlAssetState State;
			ExpectNoneRaised([&State]()
			{
				State = USourceControlHelpers::GetAssetSourceControlState(TestAssetPath);
			});
			TestTrue(TEXT("IsSourceControlled"), State.bIsSourceControlled);
			TestTrue(TEXT("CanEdit"), State.bCanEdit);
			TestEqual(TEXT("CheckedOutBy is empty"), State.CheckedOutBy, FString());
		});

		It(TEXT("Accepts the full object path form and queries the package file"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}
			FFakeSourceControlStateData StateData;
			StateData.Filename = LocalPath;
			StateData.bIsCheckedOutOther = true;
			StateData.CheckedOutOther = TEXT("alice");
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));

			const FString FullObjectPath = FString::Printf(TEXT("%s.DefaultMaterial"), TestAssetPath);
			FSourceControlAssetState State;
			ExpectNoneRaised([&State, &FullObjectPath]()
			{
				State = USourceControlHelpers::GetAssetSourceControlState(FullObjectPath);
			});
			TestFalse(TEXT("CanEdit reflects the package file's state"), State.bCanEdit);
			TestEqual(TEXT("CheckedOutBy"), State.CheckedOutBy, FString(TEXT("alice")));
		});

		It(TEXT("Reports CanEdit false and CheckedOutBy when locked by another user"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}
			FFakeSourceControlStateData StateData;
			StateData.Filename = LocalPath;
			StateData.bIsCheckedOutOther = true;
			StateData.CheckedOutOther = TEXT("alice");
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));
			FSourceControlAssetState State;
			ExpectNoneRaised([&State]()
			{
				State = USourceControlHelpers::GetAssetSourceControlState(TestAssetPath);
			});
			TestFalse(TEXT("CanEdit"), State.bCanEdit);
			TestEqual(TEXT("CheckedOutBy"), State.CheckedOutBy, FString(TEXT("alice")));
			TestTrue(TEXT("IsSourceControlled"), State.bIsSourceControlled);
		});

		It(TEXT("Reports IsSourceControlled false for an untracked file without raising"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}
			FFakeSourceControlStateData StateData;
			StateData.Filename = LocalPath;
			StateData.bIsSourceControlled = false;
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));
			FSourceControlAssetState State;
			ExpectNoneRaised([&State]()
			{
				State = USourceControlHelpers::GetAssetSourceControlState(TestAssetPath);
			});
			TestFalse(TEXT("IsSourceControlled"), State.bIsSourceControlled);
			TestTrue(TEXT("CanEdit"), State.bCanEdit);
		});

		It(TEXT("Raises when source control is disabled"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(TEXT("cannot read the source-control state"), []()
			{
				USourceControlHelpers::GetAssetSourceControlState(TestAssetPath);
			});
		});

		It(TEXT("Raises and does not report the cached state when the refresh fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}
			FFakeSourceControlStateData StateData;
			StateData.Filename = LocalPath;
			StateData.bIsCheckedOutOther = true;
			StateData.CheckedOutOther = TEXT("alice");
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			Scoped.GetFake().bSyncOperationFails = true;

			FSourceControlAssetState State;
			ExpectRaised(TEXT("cannot read the source-control state"), [&State]()
			{
				State = USourceControlHelpers::GetAssetSourceControlState(TestAssetPath);
			});
			TestEqual(TEXT("CheckedOutBy is not the cached value"), State.CheckedOutBy, FString());
			TestFalse(TEXT("IsSourceControlled"), State.bIsSourceControlled);
		});

		It(TEXT("Raises on an empty AssetPath"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("Asset does not exist"), []()
			{
				USourceControlHelpers::GetAssetSourceControlState(TEXT(""));
			});
		});

		It(TEXT("Raises on a nonexistent asset path"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("Asset does not exist"), []()
			{
				USourceControlHelpers::GetAssetSourceControlState(TEXT("/Game/DoesNotExist/NoSuchAsset"));
			});
		});
	});

	Describe(TEXT("Toolset"), [this]()
	{
		BeforeEach([this]()
		{
			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<UE::SourceControl::Private::ToolPathPermissions::FScopedTestOverride>(
				MakeFolderList({ TEXT("/Engine") }), MakeFolderList({ TEXT("/Temp") }));
		});

		It(TEXT("Stays visible when the host restricts tools"), [this]()
		{
			TStrongObjectPtr<USourceControlTestPermissionProvider> Provider(NewObject<USourceControlTestPermissionProvider>());
			Provider->bRestricted = true;
			TestFalse(TEXT("Hidden"), IToolsetProvider::Execute_IsToolsetHidden(
				GetDefault<USourceControlHelpers>(), TScriptInterface<IToolsetPermissionProvider>(Provider.Get())));
		});

		It(TEXT("Hides no tool when the host does not restrict tools"), [this]()
		{
			TStrongObjectPtr<USourceControlTestPermissionProvider> Provider(NewObject<USourceControlTestPermissionProvider>());
			TestTrue(TEXT("Nothing hidden"), IToolsetProvider::Execute_GetToolsToHide(
				GetDefault<USourceControlHelpers>(), TScriptInterface<IToolsetPermissionProvider>(Provider.Get())).IsEmpty());
		});

#if WITH_EDITOR
		It(TEXT("Hides the sync, submit, branch, changelist edit and local file tools when the host restricts tools"), [this]()
		{
			TStrongObjectPtr<USourceControlTestPermissionProvider> Provider(NewObject<USourceControlTestPermissionProvider>());
			Provider->bRestricted = true;
			const TSet<FName> Hidden(IToolsetProvider::Execute_GetToolsToHide(
				GetDefault<USourceControlHelpers>(), TScriptInterface<IToolsetPermissionProvider>(Provider.Get())));
			const TArray<FName> ExpectedHidden = SourceControlHelpersSpecToolset::GetRestrictedHiddenTools();
			TestEqual(TEXT("Hidden tool count"), Hidden.Num(), ExpectedHidden.Num());
			for (const FName Tool : ExpectedHidden)
			{
				TestTrue(FString::Printf(TEXT("%s is hidden"), *Tool.ToString()), Hidden.Contains(Tool));
			}
			for (const FName Tool : SourceControlHelpersSpecToolset::GetRestrictedVisibleTools())
			{
				TestFalse(FString::Printf(TEXT("%s is hidden"), *Tool.ToString()), Hidden.Contains(Tool));
			}
		});

		It(TEXT("Hides the restricted tools when there is no permission provider"), [this]()
		{
			const TSet<FName> Hidden(IToolsetProvider::Execute_GetToolsToHide(
				GetDefault<USourceControlHelpers>(), TScriptInterface<IToolsetPermissionProvider>()));
			const TArray<FName> ExpectedHidden = SourceControlHelpersSpecToolset::GetRestrictedHiddenTools();
			TestEqual(TEXT("Hidden tool count"), Hidden.Num(), ExpectedHidden.Num());
			for (const FName Tool : ExpectedHidden)
			{
				TestTrue(FString::Printf(TEXT("%s is hidden"), *Tool.ToString()), Hidden.Contains(Tool));
			}
		});

		It(TEXT("Also hides the tools that take a path when the host has no folder allow lists to check them against"), [this]()
		{
			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<UE::SourceControl::Private::ToolPathPermissions::FScopedTestOverride>(
				MakeFolderList({}, { TEXT("/Engine/EngineMaterials") }), nullptr);

			TStrongObjectPtr<USourceControlTestPermissionProvider> Provider(NewObject<USourceControlTestPermissionProvider>());
			Provider->bRestricted = true;
			const TSet<FName> Hidden(IToolsetProvider::Execute_GetToolsToHide(
				GetDefault<USourceControlHelpers>(), TScriptInterface<IToolsetPermissionProvider>(Provider.Get())));

			const TArray<FName> PathFreeTools = {
				GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Connect),
				GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, GetCheckedOutAssets),
				GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ListChangelists),
				GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, GetChangelistFiles),
				GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ValidateChangelist),
				GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ValidateChanges),
			};
			const TSet<FName> AllTools = SourceControlHelpersSpecToolset::GetAICallableTools();
			TestEqual(TEXT("Hidden tool count"), Hidden.Num(), AllTools.Num() - PathFreeTools.Num());
			for (const FName Tool : PathFreeTools)
			{
				TestFalse(FString::Printf(TEXT("%s is hidden"), *Tool.ToString()), Hidden.Contains(Tool));
			}
		});

		It(TEXT("Decides for every tool whether restricted hosts hide it"), [this]()
		{
			TStrongObjectPtr<USourceControlTestPermissionProvider> Provider(NewObject<USourceControlTestPermissionProvider>());
			Provider->bRestricted = true;
			const TSet<FName> Hidden(IToolsetProvider::Execute_GetToolsToHide(
				GetDefault<USourceControlHelpers>(), TScriptInterface<IToolsetPermissionProvider>(Provider.Get())));
			const TSet<FName> Visible(SourceControlHelpersSpecToolset::GetRestrictedVisibleTools());
			TestTrue(TEXT("No tool is both hidden and visible"), Hidden.Intersect(Visible).IsEmpty());

			const TSet<FName> Decided = Hidden.Union(Visible);
			for (const FName Tool : SourceControlHelpersSpecToolset::GetAICallableTools())
			{
				TestTrue(FString::Printf(TEXT("%s is listed as hidden or visible"), *Tool.ToString()), Decided.Contains(Tool));
			}
		});

		It(TEXT("Is registered with the toolset registrar while the module is loaded"), [this]()
		{
			if (!IModularFeatures::Get().IsModularFeatureAvailable(UE::Toolset::IToolsetRegistrar::ModularFeatureName))
			{
				AddWarning(TEXT("Skipped: no toolset registrar is loaded"));
				return;
			}
			TestTrue(TEXT("Registered"), FSourceControlModule::Get().IsHelpersToolsetRegistered());
		});
#endif

#if WITH_EDITOR
		It(TEXT("Exposes exactly the expected AICallable functions"), [this]()
		{
			const TSet<FName> Actual = SourceControlHelpersSpecToolset::GetAICallableTools();
			const TSet<FName> Expected = {
				TEXT("GetAssetSourceControlState"),
				TEXT("ListAssetRevisions"),
				TEXT("GetCheckedOutAssets"),
				TEXT("ListChangelists"),
				TEXT("GetChangelistFiles"),
				TEXT("CreateChangelist"),
				TEXT("MoveFilesToChangelist"),
				TEXT("EditChangelistDescription"),
				TEXT("ShelveChangelist"),
				TEXT("UnshelveChangelist"),
				TEXT("DeleteShelvedFiles"),
				TEXT("ValidateChangelist"),
				TEXT("ListSubmittedChangelists"),
				TEXT("QueryChangelistDetails"),
				TEXT("ValidateChanges"),
				TEXT("SubmitChanges"),
				TEXT("Add"),
				TEXT("CheckOut"),
				TEXT("RevertUnchanged"),
				TEXT("Resolve"),
				TEXT("ResolveComplete"),
				TEXT("CreateBranch"),
				TEXT("DeleteBranch"),
				TEXT("RestoreBranch"),
				TEXT("PushBranch"),
				TEXT("ListBranches"),
				TEXT("QueryBranch"),
				TEXT("QueryStates"),
				TEXT("QueryProvider"),
				TEXT("Connect"),
				TEXT("QueryChangedFiles"),
				TEXT("QueryFileLocations"),
				TEXT("QueryWorkspaceRevision"),
				TEXT("QueryRevisionOrder"),
				TEXT("QueryHistory"),
				TEXT("Download"),
				TEXT("SubmitChangelist"),
				TEXT("Sync"),
				TEXT("Revert"),
				TEXT("ResolveMine"),
				TEXT("ResolveTheirs"),
				TEXT("Delete"),
				TEXT("SwitchBranch"),
				TEXT("MergeBranch"),
				TEXT("RestoreAsLatest"),
				TEXT("LoadAssetRevision"),
				TEXT("LoadAssetFromFile"),
			};
			TestTrue(TEXT("AICallable functions are the expected set"), Actual.Num() == Expected.Num() && Actual.Includes(Expected));
		});
#endif
	});

#if WITH_EDITOR
	Describe(TEXT("PathPermissions"), [this]()
	{
		// The saved directory is the /Temp mount, so the visible list grants the project's folder, as UEFN grants the project plugin.
		const FString TestRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("SourceControlPathPermissions"));
		const FString ProjectDirectory = TestRoot / TEXT("Project");
		const FString InsideFile = ProjectDirectory / TEXT("Inside.txt");
		const FString OutsideFile = TestRoot / TEXT("Outside.txt");
		const TCHAR* const VisiblePackage = TEXT("/Engine/BasicShapes/Cube");

		BeforeEach([this, ProjectDirectory]()
		{
			IFileManager::Get().MakeDirectory(*ProjectDirectory, /*Tree=*/true);
			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<UE::SourceControl::Private::ToolPathPermissions::FScopedTestOverride>(
				MakeFolderList({ TEXT("/Engine/BasicShapes"), TEXT("/Temp/SourceControlPathPermissions/Project") }), MakeFolderList({ TEXT("/Temp") }),
				TArray<FString>{ ProjectDirectory });
		});

		AfterEach([TestRoot]()
		{
			IFileManager::Get().DeleteDirectory(*TestRoot, /*RequireExists=*/false, /*Tree=*/true);
		});

		It(TEXT("Lets every path through when the folder lists have no allow entries"), [this, OutsideFile]()
		{
			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<UE::SourceControl::Private::ToolPathPermissions::FScopedTestOverride>(
				MakeFolderList({}, { TEXT("/Engine/EngineMaterials") }), nullptr, TArray<FString>());
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Add({ OutsideFile }));
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Added once"), Scoped.GetFake().NumMarkForAdds, 1);
		});

		It(TEXT("Refuses to change files outside the project"), [this, OutsideFile]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Add({ OutsideFile }));
			TestTrue(TEXT("Error says what the editor allows"), Result->Error.Contains(TEXT("only lets source control tools change files of the open project")));
			TestTrue(TEXT("Error names the file"), Result->Error.Contains(OutsideFile));
			ExpectRaised(TEXT("only lets source control tools change files of the open project"), [OutsideFile]()
			{
				USourceControlHelpers::Revert({ OutsideFile });
			});
			TestEqual(TEXT("Nothing added"), Scoped.GetFake().NumMarkForAdds, 0);
			TestEqual(TEXT("Nothing reverted"), Scoped.GetFake().NumReverts, 0);
		});

		It(TEXT("Changes files inside the project"), [this, InsideFile]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Result(USourceControlHelpers::Add({ InsideFile }));
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Added the file"), Scoped.GetFake().LastMarkedForAddFiles, TArray<FString>{ InsideFile });
		});

		It(TEXT("Refuses to change directories, project and plugin descriptors and repository metadata"), [this, ProjectDirectory]()
		{
			FScopedFakeSourceControl Scoped;
			const TArray<FString> Paths = {
				ProjectDirectory,
				ProjectDirectory / TEXT("Plugins/Folder"),
				ProjectDirectory / TEXT("Project.uefnproject"),
				ProjectDirectory / TEXT("Project.vkproject"),
				ProjectDirectory / TEXT("Project.uproject"),
				ProjectDirectory / TEXT("Plugins/Plugin/Plugin.uplugin"),
				ProjectDirectory / TEXT(".lore/config.json"),
				ProjectDirectory / TEXT(".loreignore"),
				ProjectDirectory / TEXT(".urcignore"),
			};
			for (const FString& Path : Paths)
			{
				ExpectRaised(TEXT("and not directories"), [Path]()
				{
					USourceControlHelpers::Revert({ Path });
				});
			}
			TestEqual(TEXT("Nothing reverted"), Scoped.GetFake().NumReverts, 0);
		});

		It(TEXT("Refuses paths that the file system or a provider would expand or read differently"), [this, ProjectDirectory, InsideFile, VisiblePackage]()
		{
			using namespace UE::SourceControl::Private::ToolPathPermissions;
			TArray<FString> Paths = {
				ProjectDirectory / TEXT("../Outside.txt"),
				ProjectDirectory / TEXT("a...b.txt"),
				ProjectDirectory / TEXT("a*.txt"),
				ProjectDirectory / TEXT("a@1.txt"),
				ProjectDirectory / TEXT("a#1.txt"),
				ProjectDirectory / TEXT("Folder./Inside.txt"),
				ProjectDirectory / TEXT("Folder /Inside.txt"),
				ProjectDirectory / TEXT("NUL.txt"),
				ProjectDirectory / TEXT("Com1.verse"),
				ProjectDirectory / TEXT("a<b.txt"),
				ProjectDirectory,
				FString(VisiblePackage) + TEXT(".uasset"),
			};
#if PLATFORM_WINDOWS
			Paths.Append({ FString(TEXT("C:Inside.txt")), FString(TEXT("//Server/Share/Inside.txt")), InsideFile + TEXT(":Stream") });
#endif
			for (const FString& Path : Paths)
			{
				TestTrue(*FString::Printf(TEXT("%s is refused"), *Path), CheckFiles({ Path }, EPathAccess::Read).HasError());
			}
			TestFalse(TEXT("A plain project file is accepted"), CheckFiles({ InsideFile }, EPathAccess::Read).HasError());
		});

		It(TEXT("Checks package files against both folder lists, with deny entries winning"), [this, ProjectDirectory, TestRoot]()
		{
			using namespace UE::SourceControl::Private::ToolPathPermissions;
			const FString CubeFile = FPaths::ConvertRelativePathToFull(FPaths::EngineContentDir() / TEXT("BasicShapes/Cube.uasset"));
			const FString TempPackageFile = TestRoot / TEXT("Temp.uasset");

			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<FScopedTestOverride>(
				MakeFolderList({ TEXT("/Engine/BasicShapes") }), MakeFolderList({ TEXT("/Engine/BasicShapes"), TEXT("/Temp") }), TArray<FString>{ ProjectDirectory });
			TestFalse(TEXT("A visible and writable package can be changed"), CheckFiles({ CubeFile }, EPathAccess::Write).HasError());

			// Inside the project, so only the visible list can refuse it.
			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<FScopedTestOverride>(
				MakeFolderList({ TEXT("/Engine/BasicShapes") }), MakeFolderList({ TEXT("/Temp") }), TArray<FString>{ TestRoot });
			TestTrue(TEXT("A writable package the editor hides cannot be read"), CheckFiles({ TempPackageFile }, EPathAccess::Read).HasError());

			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<FScopedTestOverride>(
				MakeFolderList({ TEXT("/Engine") }, { TEXT("/Engine/BasicShapes") }), MakeFolderList({ TEXT("/Temp") }), TArray<FString>{ ProjectDirectory });
			TestTrue(TEXT("A denied folder stays hidden under an allowed one"), CheckFiles({ CubeFile }, EPathAccess::Read).HasError());
		});

		It(TEXT("Applies a denied folder to every file in it, also when the list grants nothing"), [this, ProjectDirectory, InsideFile]()
		{
			using namespace UE::SourceControl::Private::ToolPathPermissions;
			const TCHAR* const HiddenFolder = TEXT("/Temp/SourceControlPathPermissions/Project/Hidden");
			const FString HiddenFile = ProjectDirectory / TEXT("Hidden/Notes.txt");

			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<FScopedTestOverride>(
				MakeFolderList({ TEXT("/Temp/SourceControlPathPermissions/Project") }, { HiddenFolder }), MakeFolderList({ TEXT("/Temp") }),
				TArray<FString>{ ProjectDirectory });
			TestTrue(TEXT("A file that is not a package is refused"), CheckFiles({ HiddenFile }, EPathAccess::Read).HasError());
			TestTrue(TEXT("A package is refused"), CheckFiles({ ProjectDirectory / TEXT("Hidden/Asset.uasset") }, EPathAccess::Read).HasError());
			TestTrue(TEXT("A text package is refused"), CheckFiles({ ProjectDirectory / TEXT("Hidden/Asset.utxt") }, EPathAccess::Read).HasError());

			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<FScopedTestOverride>(
				MakeFolderList({}, { HiddenFolder }), MakeFolderList({ TEXT("/Temp") }), TArray<FString>{ ProjectDirectory });
			TestTrue(TEXT("A deny-only list still denies"), CheckFiles({ HiddenFile }, EPathAccess::Read).HasError());
			TestFalse(TEXT("Other project files are read"), CheckFiles({ InsideFile }, EPathAccess::Read).HasError());
		});

		It(TEXT("Checks a folder whose name has a dot as that whole name"), [this, TestRoot]()
		{
			using namespace UE::SourceControl::Private::ToolPathPermissions;
			TestTrue(TEXT("A sibling of the allowed folder is refused"),
				CheckFiles({ TestRoot / TEXT("Project.old/Asset.uasset") }, EPathAccess::Read).HasError());
		});

		It(TEXT("Names refused paths as the caller gave them"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString MissingFile = TEXT("../SourceControlPathPermissionsMissing/Missing.txt");
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> States(USourceControlHelpers::QueryStates({ MissingFile }));
			TestTrue(TEXT("Error names the path as given"), States->Error.Contains(MissingFile));
		});

		It(TEXT("Reads a package the editor shows but does not change it"), [this, VisiblePackage]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> States(USourceControlHelpers::QueryStates({ VisiblePackage }));
			TestEqual(TEXT("No error reading"), States->Error, FString());
			TestEqual(TEXT("Status queried once"), Scoped.GetFake().NumUpdateStatuses, 1);

			TStrongObjectPtr<UAsyncFunctionResultVoid> CheckedOut(USourceControlHelpers::CheckOut({ VisiblePackage }));
			TestTrue(TEXT("Check out refused"), CheckedOut->Error.Contains(TEXT("only lets source control tools change files of the open project")));
			TestEqual(TEXT("Nothing checked out"), Scoped.GetFake().NumCheckOuts, 0);
		});

		It(TEXT("Refuses other files in a folder the editor shows outside the project"), [this]()
		{
			const FString VisibleFile = FPaths::ConvertRelativePathToFull(FPaths::EngineContentDir() / TEXT("BasicShapes/Notes.txt"));
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> States(USourceControlHelpers::QueryStates({ VisibleFile }));
			TestTrue(TEXT("Read refused"), States->Error.Contains(TEXT("only lets source control tools read files of the open project")));
			TestEqual(TEXT("Nothing queried"), Scoped.GetFake().NumUpdateStatuses, 0);
		});

		It(TEXT("Reports a hidden package as missing, and refuses its history"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("Asset does not exist"), []()
			{
				USourceControlHelpers::GetAssetSourceControlState(TestAssetPath);
			});
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> Revisions(USourceControlHelpers::ListAssetRevisions(TestAssetPath));
			TestTrue(TEXT("Revisions report a missing asset"), Revisions->Error.Contains(TEXT("Asset does not exist")));
			TStrongObjectPtr<UAsyncFunctionResultString> Loaded(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("")));
			TestTrue(TEXT("Loading completed"), Loaded->bIsComplete);
			TestTrue(TEXT("Loading reports a missing asset"), Loaded->Error.Contains(TEXT("asset does not exist")));
			TStrongObjectPtr<UAsyncFunctionResultSourceControlRevisions> History(USourceControlHelpers::QueryHistory(TestAssetPath));
			TestTrue(TEXT("History refused"), History->Error.Contains(TEXT("only lets source control tools read files of the open project")));
			TestEqual(TEXT("Status never queried"), Scoped.GetFake().NumUpdateStatuses, 0);
		});

		It(TEXT("Refuses files when no project is under revision control, but still reports the provider status"), [this, InsideFile, TestRoot]()
		{
			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<UE::SourceControl::Private::ToolPathPermissions::FScopedTestOverride>(
				MakeFolderList({ TEXT("/Engine/BasicShapes") }), MakeFolderList({ TEXT("/Temp") }), TArray<FString>());
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultVoid> Added(USourceControlHelpers::Add({ InsideFile }));
			TestTrue(TEXT("Add refused"), Added->Error.Contains(TEXT("no project under revision control is open")));
			TestEqual(TEXT("Nothing added"), Scoped.GetFake().NumMarkForAdds, 0);
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> ProviderStatus(USourceControlHelpers::QueryProvider());
			TestEqual(TEXT("Provider status for the default repository"), ProviderStatus->Error, FString());
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> OtherStatus(USourceControlHelpers::QueryProvider(TestRoot));
			TestTrue(TEXT("Provider status for a directory refused"), OtherStatus->Error.Contains(TEXT("no project under revision control is open")));
		});

		It(TEXT("Only reads project files when the visible list has no allow entries"), [this, ProjectDirectory, InsideFile, VisiblePackage]()
		{
			PathPermissionsOverride.Reset();
			PathPermissionsOverride = MakeUnique<UE::SourceControl::Private::ToolPathPermissions::FScopedTestOverride>(
				MakeFolderList({}, { TEXT("/Engine/EngineMaterials") }), MakeFolderList({ TEXT("/Temp") }), TArray<FString>{ ProjectDirectory });
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> PackageStates(USourceControlHelpers::QueryStates({ VisiblePackage }));
			TestTrue(TEXT("Package outside the project refused"), PackageStates->Error.Contains(TEXT("only lets source control tools read files of the open project")));
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStates> FileStates(USourceControlHelpers::QueryStates({ InsideFile }));
			TestEqual(TEXT("Project file read"), FileStates->Error, FString());
			TestEqual(TEXT("Status queried once"), Scoped.GetFake().NumUpdateStatuses, 1);
		});

		It(TEXT("Checks the Repository argument against the project"), [this, ProjectDirectory, TestRoot]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> Outside(USourceControlHelpers::QueryProvider(TestRoot));
			TestTrue(TEXT("Repository outside the project refused"), Outside->Error.Contains(TEXT("refused")));
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> VisibleFolder(USourceControlHelpers::QueryProvider(
				FPaths::ConvertRelativePathToFull(FPaths::EngineContentDir() / TEXT("BasicShapes"))));
			TestTrue(TEXT("Repository in a visible folder outside the project refused"), VisibleFolder->Error.Contains(TEXT("refused")));
			TStrongObjectPtr<UAsyncFunctionResultSourceControlStringMap> DefaultStatus(USourceControlHelpers::QueryProvider());
			TestEqual(TEXT("No error for the default repository"), DefaultStatus->Error, FString());
			TestEqual(TEXT("Default repository is the project"), Scoped.GetFake().LastStatusPath, ProjectDirectory);
		});
	});

	Describe(TEXT("Sync"), [this]()
	{
		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::Sync();
			});
		});

		It(TEXT("Raises when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("repository directory does not exist"), []()
			{
				USourceControlHelpers::Sync(TEXT(""), FPaths::ProjectSavedDir() / TEXT("NoSuchSyncRepository"));
			});
			TestEqual(TEXT("Nothing synced"), Scoped.GetFake().NumSyncs, 0);
		});

		It(TEXT("Raises without syncing when the preview fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("SyncPreview") };
			ExpectRaised(TEXT("failed to preview the sync"), []()
			{
				USourceControlHelpers::Sync();
			});
			TestEqual(TEXT("Nothing synced"), Scoped.GetFake().NumSyncs, 0);
		});

		It(TEXT("Syncs every repository to the latest revision when given no arguments"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString AffectedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("SyncAffected.txt"));
			Scoped.GetFake().SyncPreviewAffectedFiles = { AffectedFile.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()) };

			TArray<FString> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::Sync();
			});
			TestEqual(TEXT("Returns the affected files with forward slashes"), Result, TArray<FString>{ AffectedFile });
			TestEqual(TEXT("Synced once"), Scoped.GetFake().NumSyncs, 1);
			TestEqual(TEXT("Synced without files"), Scoped.GetFake().LastSyncedFiles.Num(), 0);
			TestEqual(TEXT("Synced to the latest revision"), Scoped.GetFake().LastSyncedRevision, FString());
		});

		It(TEXT("Syncs the given repository to the given revision"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());

			ExpectNoneRaised([]()
			{
				USourceControlHelpers::Sync(TEXT("42"), FPaths::ProjectDir());
			});
			TestEqual(TEXT("Synced the repository"), Scoped.GetFake().LastSyncedFiles, TArray<FString>{ Repository });
			TestEqual(TEXT("Synced to the revision"), Scoped.GetFake().LastSyncedRevision, FString(TEXT("42")));
		});

		It(TEXT("Raises with the provider's reason when the sync fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("Sync") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("server unreachable")) };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::Sync();
			});
			TestTrue(TEXT("Raises that the sync failed"), Raised.Contains(TEXT("failed to sync")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("server unreachable")));
		});

		It(TEXT("Raises without syncing when an affected loaded package has unsaved changes"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			UPackage* DirtyPackage = CreatePackage(TEXT("/Game/SourceControlSyncTest/DirtyPackage"));
			DirtyPackage->SetDirtyFlag(true);
			ON_SCOPE_EXIT
			{
				DirtyPackage->SetDirtyFlag(false);
				DirtyPackage->MarkAsGarbage();
			};
			Scoped.GetFake().SyncPreviewAffectedFiles = {
				FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(DirtyPackage->GetName(), FPackageName::GetAssetPackageExtension()))
			};

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::Sync();
			});
			TestTrue(TEXT("Raises about unsaved changes"), Raised.Contains(TEXT("the operation would discard unsaved changes")));
			TestTrue(TEXT("Raises the package name"), Raised.Contains(DirtyPackage->GetName()));
			TestEqual(TEXT("Nothing synced"), Scoped.GetFake().NumSyncs, 0);
		});
	});

	Describe(TEXT("Revert"), [this]()
	{
		It(TEXT("Raises when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("at least one file required"), []()
			{
				USourceControlHelpers::Revert({});
			});
			TestEqual(TEXT("Nothing reverted"), Scoped.GetFake().NumReverts, 0);
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::Revert({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertFile.txt")) });
			});
			TestEqual(TEXT("Nothing reverted"), Scoped.GetFake().NumReverts, 0);
		});

		It(TEXT("Reverts the given files and returns their absolute paths"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertFile.txt"));
			TArray<FString> Result;
			ExpectNoneRaised([&File, &Result]()
			{
				Result = USourceControlHelpers::Revert({ File.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()) });
			});
			TestEqual(TEXT("Reverted once"), Scoped.GetFake().NumReverts, 1);
			TestEqual(TEXT("Reverted the file"), Scoped.GetFake().LastRevertedFiles, TArray<FString>{ File });
			TestEqual(TEXT("Returns the reverted file with forward slashes"), Result, TArray<FString>{ File });
		});

		It(TEXT("Raises with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("Revert") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("file not opened")) };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::Revert({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertFile.txt")) });
			});
			TestTrue(TEXT("Raises that the revert failed"), Raised.Contains(TEXT("failed to revert the files")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("file not opened")));
		});
	});

	Describe(TEXT("RevertUnchanged"), [this]()
	{
		It(TEXT("Raises when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("at least one file required"), []()
			{
				USourceControlHelpers::RevertUnchanged({});
			});
			TestEqual(TEXT("Nothing reverted"), Scoped.GetFake().NumReverts, 0);
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::RevertUnchanged({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertUnchangedFile.txt")) });
			});
			TestEqual(TEXT("Nothing reverted"), Scoped.GetFake().NumReverts, 0);
		});

		It(TEXT("Soft reverts only the checked out files that are not modified and returns them"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString UnchangedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertUnchangedClean.txt"));
			const FString ModifiedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertUnchangedModified.txt"));
			const FString NotCheckedOutFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertUnchangedNotCheckedOut.txt"));
			FFakeSourceControlStateData Unchanged;
			Unchanged.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(UnchangedFile, MoveTemp(Unchanged));
			FFakeSourceControlStateData Modified;
			Modified.bIsCheckedOut = true;
			Modified.bIsModified = true;
			Scoped.GetFake().SetStateFor(ModifiedFile, MoveTemp(Modified));
			Scoped.GetFake().SetStateFor(NotCheckedOutFile, FFakeSourceControlStateData());

			TArray<FString> Result;
			ExpectNoneRaised([&UnchangedFile, &ModifiedFile, &NotCheckedOutFile, &Result]()
			{
				Result = USourceControlHelpers::RevertUnchanged({ UnchangedFile.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()), ModifiedFile, NotCheckedOutFile });
			});
			TestEqual(TEXT("Returns the unchanged file with forward slashes"), Result, TArray<FString>{ UnchangedFile });
			TestEqual(TEXT("Reverted the unchanged file"), Scoped.GetFake().LastRevertedFiles, TArray<FString>{ UnchangedFile });
			TestTrue(TEXT("Reverted softly"), Scoped.GetFake().bLastRevertWasSoft);
			TestTrue(TEXT("Asked for the modified state"), Scoped.GetFake().bLastUpdateStatusRequestedModifiedState);
		});

		It(TEXT("Reverts nothing and returns no files when every file is modified or not checked out"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString ModifiedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertUnchangedModified.txt"));
			FFakeSourceControlStateData Modified;
			Modified.bIsCheckedOut = true;
			Modified.bIsModified = true;
			Scoped.GetFake().SetStateFor(ModifiedFile, MoveTemp(Modified));

			TArray<FString> Result;
			ExpectNoneRaised([&ModifiedFile, &Result]()
			{
				Result = USourceControlHelpers::RevertUnchanged({ ModifiedFile });
			});
			TestEqual(TEXT("Returns no files"), Result.Num(), 0);
			TestEqual(TEXT("Reverted nothing"), Scoped.GetFake().NumReverts, 0);
		});

		It(TEXT("Raises with the provider's reason when the revert fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString UnchangedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("RevertUnchangedClean.txt"));
			FFakeSourceControlStateData Unchanged;
			Unchanged.bIsCheckedOut = true;
			Scoped.GetFake().SetStateFor(UnchangedFile, MoveTemp(Unchanged));
			Scoped.GetFake().OperationsToFail = { FName("Revert") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("lock is held by another user")) };

			const FString Raised = CaptureRaisedErrors([&UnchangedFile]()
			{
				USourceControlHelpers::RevertUnchanged({ UnchangedFile });
			});
			TestTrue(TEXT("Raises that the revert failed"), Raised.Contains(TEXT("failed to revert the unchanged files")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("lock is held by another user")));
		});
	});

	Describe(TEXT("ResolveMine"), [this]()
	{
		It(TEXT("Raises when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("at least one file required"), []()
			{
				USourceControlHelpers::ResolveMine({});
			});
			TestEqual(TEXT("Nothing resolved"), Scoped.GetFake().NumResolveMines, 0);
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::ResolveMine({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveMineFile.txt")) });
			});
			TestEqual(TEXT("Nothing resolved"), Scoped.GetFake().NumResolveMines, 0);
		});

		It(TEXT("Resolves the given files and returns their absolute paths"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveMineFile.txt"));
			TArray<FString> Result;
			ExpectNoneRaised([&File, &Result]()
			{
				Result = USourceControlHelpers::ResolveMine({ File.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()) });
			});
			TestEqual(TEXT("Resolved once"), Scoped.GetFake().NumResolveMines, 1);
			TestEqual(TEXT("Resolved the file"), Scoped.GetFake().LastResolvedMineFiles, TArray<FString>{ File });
			TestEqual(TEXT("Returns the resolved file with forward slashes"), Result, TArray<FString>{ File });
		});

		It(TEXT("Raises with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("ResolveMine") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("file is not conflicted")) };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::ResolveMine({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveMineFile.txt")) });
			});
			TestTrue(TEXT("Raises that the resolve failed"), Raised.Contains(TEXT("failed to resolve the files with the local version")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("file is not conflicted")));
		});

		It(TEXT("Raises without resolving when a loaded package of the files has unsaved changes"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			UPackage* DirtyPackage = CreatePackage(TEXT("/Game/SourceControlResolveMineTest/DirtyPackage"));
			DirtyPackage->SetDirtyFlag(true);
			ON_SCOPE_EXIT
			{
				DirtyPackage->SetDirtyFlag(false);
				DirtyPackage->MarkAsGarbage();
			};
			const FString File = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(DirtyPackage->GetName(), FPackageName::GetAssetPackageExtension()));

			const FString Raised = CaptureRaisedErrors([&File]()
			{
				USourceControlHelpers::ResolveMine({ File });
			});
			TestTrue(TEXT("Raises about unsaved changes"), Raised.Contains(TEXT("the operation would discard unsaved changes")));
			TestTrue(TEXT("Raises the package name"), Raised.Contains(DirtyPackage->GetName()));
			TestEqual(TEXT("Nothing resolved"), Scoped.GetFake().NumResolveMines, 0);
		});
	});

	Describe(TEXT("ResolveTheirs"), [this]()
	{
		It(TEXT("Raises when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("at least one file required"), []()
			{
				USourceControlHelpers::ResolveTheirs({});
			});
			TestEqual(TEXT("Nothing resolved"), Scoped.GetFake().NumResolveTheirs, 0);
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::ResolveTheirs({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveTheirsFile.txt")) });
			});
			TestEqual(TEXT("Nothing resolved"), Scoped.GetFake().NumResolveTheirs, 0);
		});

		It(TEXT("Resolves the given files and returns their absolute paths"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveTheirsFile.txt"));
			TArray<FString> Result;
			ExpectNoneRaised([&File, &Result]()
			{
				Result = USourceControlHelpers::ResolveTheirs({ File.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()) });
			});
			TestEqual(TEXT("Resolved once"), Scoped.GetFake().NumResolveTheirs, 1);
			TestEqual(TEXT("Resolved the file"), Scoped.GetFake().LastResolvedTheirsFiles, TArray<FString>{ File });
			TestEqual(TEXT("Returns the resolved file with forward slashes"), Result, TArray<FString>{ File });
		});

		It(TEXT("Raises with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("ResolveTheirs") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("file is not conflicted")) };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::ResolveTheirs({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("ResolveTheirsFile.txt")) });
			});
			TestTrue(TEXT("Raises that the resolve failed"), Raised.Contains(TEXT("failed to resolve the files with the incoming version")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("file is not conflicted")));
		});

		It(TEXT("Raises without resolving when a loaded package of the files has unsaved changes"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			UPackage* DirtyPackage = CreatePackage(TEXT("/Game/SourceControlResolveTheirsTest/DirtyPackage"));
			DirtyPackage->SetDirtyFlag(true);
			ON_SCOPE_EXIT
			{
				DirtyPackage->SetDirtyFlag(false);
				DirtyPackage->MarkAsGarbage();
			};
			const FString File = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(DirtyPackage->GetName(), FPackageName::GetAssetPackageExtension()));

			const FString Raised = CaptureRaisedErrors([&File]()
			{
				USourceControlHelpers::ResolveTheirs({ File });
			});
			TestTrue(TEXT("Raises about unsaved changes"), Raised.Contains(TEXT("the operation would discard unsaved changes")));
			TestTrue(TEXT("Raises the package name"), Raised.Contains(DirtyPackage->GetName()));
			TestEqual(TEXT("Nothing resolved"), Scoped.GetFake().NumResolveTheirs, 0);
		});
	});

	Describe(TEXT("Delete"), [this]()
	{
		It(TEXT("Raises when no files are given"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("at least one file required"), []()
			{
				USourceControlHelpers::Delete({});
			});
			TestEqual(TEXT("Nothing deleted"), Scoped.GetFake().NumDeletes, 0);
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::Delete({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DeleteFile.txt")) });
			});
			TestEqual(TEXT("Nothing deleted"), Scoped.GetFake().NumDeletes, 0);
		});

		It(TEXT("Deletes the given files and returns their absolute paths"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DeleteFile.txt"));
			TArray<FString> Result;
			ExpectNoneRaised([&File, &Result]()
			{
				Result = USourceControlHelpers::Delete({ File.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()) });
			});
			TestEqual(TEXT("Deleted once"), Scoped.GetFake().NumDeletes, 1);
			TestEqual(TEXT("Deleted the file"), Scoped.GetFake().LastDeletedFiles, TArray<FString>{ File });
			TestEqual(TEXT("Returns the deleted file with forward slashes"), Result, TArray<FString>{ File });
		});

		It(TEXT("Raises with the provider's reason when the provider refuses"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("Delete") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("file not tracked")) };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::Delete({ FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("DeleteFile.txt")) });
			});
			TestTrue(TEXT("Raises that the delete failed"), Raised.Contains(TEXT("failed to delete the files")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("file not tracked")));
		});
	});

	Describe(TEXT("SwitchBranch"), [this]()
	{
		It(TEXT("Raises when the branch is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("branch must not be empty"), []()
			{
				USourceControlHelpers::SwitchBranch(TEXT(""));
			});
			TestEqual(TEXT("Nothing switched"), Scoped.GetFake().NumBranchSwitches, 0);
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::SwitchBranch(TEXT("Feature"));
			});
		});

		It(TEXT("Raises when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("repository directory does not exist"), []()
			{
				USourceControlHelpers::SwitchBranch(TEXT("Feature"), FPaths::ProjectSavedDir() / TEXT("NoSuchSwitchRepository"));
			});
			TestEqual(TEXT("Nothing switched"), Scoped.GetFake().NumBranchSwitches, 0);
		});

		It(TEXT("Raises without switching when the preview fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchSwitchPreview") };
			ExpectRaised(TEXT("failed to preview the branch switch"), []()
			{
				USourceControlHelpers::SwitchBranch(TEXT("Feature"));
			});
			TestEqual(TEXT("Nothing switched"), Scoped.GetFake().NumBranchSwitches, 0);
		});

		It(TEXT("Switches the repository of the project and returns the affected files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString AffectedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("SwitchAffected.txt"));
			Scoped.GetFake().BranchSwitchPreviewAffectedFiles = { AffectedFile.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()) };

			TArray<FString> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::SwitchBranch(TEXT("Feature"));
			});
			TestEqual(TEXT("Returns the affected files with forward slashes"), Result, TArray<FString>{ AffectedFile });
			TestEqual(TEXT("Switched once"), Scoped.GetFake().NumBranchSwitches, 1);
			TestEqual(TEXT("Switched to the branch"), Scoped.GetFake().LastSwitchedBranch, FString(TEXT("Feature")));
			TestEqual(TEXT("Switched without files"), Scoped.GetFake().LastBranchSwitchFiles.Num(), 0);
		});

		It(TEXT("Switches the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());

			ExpectNoneRaised([]()
			{
				USourceControlHelpers::SwitchBranch(TEXT("Feature"), FPaths::ProjectDir());
			});
			TestEqual(TEXT("Switched the repository"), Scoped.GetFake().LastBranchSwitchFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Raises with the provider's reason when the switch fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchSwitch") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("pending changes")) };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::SwitchBranch(TEXT("Feature"));
			});
			TestTrue(TEXT("Raises that the switch failed"), Raised.Contains(TEXT("failed to switch the branch")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("pending changes")));
		});

		It(TEXT("Raises without switching when an affected loaded package has unsaved changes"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			UPackage* DirtyPackage = CreatePackage(TEXT("/Game/SourceControlSwitchTest/DirtyPackage"));
			DirtyPackage->SetDirtyFlag(true);
			ON_SCOPE_EXIT
			{
				DirtyPackage->SetDirtyFlag(false);
				DirtyPackage->MarkAsGarbage();
			};
			Scoped.GetFake().BranchSwitchPreviewAffectedFiles = {
				FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(DirtyPackage->GetName(), FPackageName::GetAssetPackageExtension()))
			};

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::SwitchBranch(TEXT("Feature"));
			});
			TestTrue(TEXT("Raises about unsaved changes"), Raised.Contains(TEXT("the operation would discard unsaved changes")));
			TestTrue(TEXT("Raises the package name"), Raised.Contains(DirtyPackage->GetName()));
			TestEqual(TEXT("Nothing switched"), Scoped.GetFake().NumBranchSwitches, 0);
		});
	});

	Describe(TEXT("MergeBranch"), [this]()
	{
		It(TEXT("Raises when the branch is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("branch must not be empty"), []()
			{
				USourceControlHelpers::MergeBranch(TEXT(""));
			});
			TestEqual(TEXT("Nothing merged"), Scoped.GetFake().NumBranchMerges, 0);
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::MergeBranch(TEXT("Feature"));
			});
		});

		It(TEXT("Raises when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("repository directory does not exist"), []()
			{
				USourceControlHelpers::MergeBranch(TEXT("Feature"), FPaths::ProjectSavedDir() / TEXT("NoSuchMergeRepository"));
			});
			TestEqual(TEXT("Nothing merged"), Scoped.GetFake().NumBranchMerges, 0);
		});

		It(TEXT("Raises without merging when the preview fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchMergePreview") };
			ExpectRaised(TEXT("failed to preview the branch merge"), []()
			{
				USourceControlHelpers::MergeBranch(TEXT("Feature"));
			});
			TestEqual(TEXT("Nothing merged"), Scoped.GetFake().NumBranchMerges, 0);
		});

		It(TEXT("Raises without merging when the preview finds no changes"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("no changes to merge"), []()
			{
				USourceControlHelpers::MergeBranch(TEXT("Feature"));
			});
			TestEqual(TEXT("Nothing merged"), Scoped.GetFake().NumBranchMerges, 0);
		});

		It(TEXT("Merges into the repository of the project and returns the affected files"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString AffectedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("MergeAffected.txt"));
			Scoped.GetFake().BranchMergePreviewAffectedFiles = { AffectedFile.Replace(TEXT("/"), FPlatformMisc::GetDefaultPathSeparator()) };

			TArray<FString> Result;
			ExpectNoneRaised([&Result]()
			{
				Result = USourceControlHelpers::MergeBranch(TEXT("Feature"));
			});
			TestEqual(TEXT("Returns the affected files with forward slashes"), Result, TArray<FString>{ AffectedFile });
			TestEqual(TEXT("Merged once"), Scoped.GetFake().NumBranchMerges, 1);
			TestEqual(TEXT("Merged the branch"), Scoped.GetFake().LastMergedBranch, FString(TEXT("Feature")));
			TestEqual(TEXT("Merged without files"), Scoped.GetFake().LastBranchMergeFiles.Num(), 0);
		});

		It(TEXT("Merges into the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			Scoped.GetFake().BranchMergePreviewAffectedFiles = { FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("MergeAffected.txt")) };

			ExpectNoneRaised([]()
			{
				USourceControlHelpers::MergeBranch(TEXT("Feature"), FPaths::ProjectDir());
			});
			TestEqual(TEXT("Merged into the repository"), Scoped.GetFake().LastBranchMergeFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Raises with the provider's reason when the merge fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().OperationsToFail = { FName("BranchMerge") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("unresolved conflicts")) };
			Scoped.GetFake().BranchMergePreviewAffectedFiles = { FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("MergeAffected.txt")) };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::MergeBranch(TEXT("Feature"));
			});
			TestTrue(TEXT("Raises that the merge failed"), Raised.Contains(TEXT("failed to merge the branch")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("unresolved conflicts")));
		});

		It(TEXT("Raises without merging when an affected loaded package has unsaved changes"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			UPackage* DirtyPackage = CreatePackage(TEXT("/Game/SourceControlMergeTest/DirtyPackage"));
			DirtyPackage->SetDirtyFlag(true);
			ON_SCOPE_EXIT
			{
				DirtyPackage->SetDirtyFlag(false);
				DirtyPackage->MarkAsGarbage();
			};
			Scoped.GetFake().BranchMergePreviewAffectedFiles = {
				FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(DirtyPackage->GetName(), FPackageName::GetAssetPackageExtension()))
			};

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::MergeBranch(TEXT("Feature"));
			});
			TestTrue(TEXT("Raises about unsaved changes"), Raised.Contains(TEXT("the operation would discard unsaved changes")));
			TestTrue(TEXT("Raises the package name"), Raised.Contains(DirtyPackage->GetName()));
			TestEqual(TEXT("Nothing merged"), Scoped.GetFake().NumBranchMerges, 0);
		});
	});

	Describe(TEXT("RestoreAsLatest"), [this]()
	{
		It(TEXT("Raises when the description is empty"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("description must not be empty"), []()
			{
				USourceControlHelpers::RestoreAsLatest(TEXT(""));
			});
			TestEqual(TEXT("Nothing restored"), Scoped.GetFake().NumRestores, 0);
		});

		It(TEXT("Raises when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			ExpectRaised(SourceControlOffAction, []()
			{
				USourceControlHelpers::RestoreAsLatest(TEXT("desc"));
			});
		});

		It(TEXT("Raises when the repository directory does not exist"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectRaised(TEXT("repository directory does not exist"), []()
			{
				USourceControlHelpers::RestoreAsLatest(TEXT("desc"), FPaths::ProjectSavedDir() / TEXT("NoSuchRestoreRepository"));
			});
			TestEqual(TEXT("Nothing restored"), Scoped.GetFake().NumRestores, 0);
		});

		It(TEXT("Restores on the project directory when given no repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			ExpectNoneRaised([]()
			{
				USourceControlHelpers::RestoreAsLatest(TEXT("desc"));
			});
			TestEqual(TEXT("Restored once"), Scoped.GetFake().NumRestores, 1);
			TestEqual(TEXT("Restored with the description"), Scoped.GetFake().LastRestoreDescription, FString(TEXT("desc")));
			TestEqual(TEXT("Restored on the project directory"), Scoped.GetFake().LastRestoreFiles,
				TArray<FString>{ FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()) });
		});

		It(TEXT("Restores on the given repository"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString Repository = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir());
			ExpectNoneRaised([]()
			{
				USourceControlHelpers::RestoreAsLatest(TEXT("desc"), FPaths::ProjectSavedDir());
			});
			TestEqual(TEXT("Restored on the repository"), Scoped.GetFake().LastRestoreFiles, TArray<FString>{ Repository });
		});

		It(TEXT("Raises with the provider's reason and the files checked out by other users when the restore fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LockedFile = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / TEXT("RestoreLocked.uasset"));
			Scoped.GetFake().OperationsToFail = { FName("Restore") };
			Scoped.GetFake().FailureErrorMessages = { FText::FromString(TEXT("locked files")) };
			Scoped.GetFake().RestoreCheckedOutFiles = { LockedFile };

			const FString Raised = CaptureRaisedErrors([]()
			{
				USourceControlHelpers::RestoreAsLatest(TEXT("desc"));
			});
			TestTrue(TEXT("Raises that the restore failed"), Raised.Contains(TEXT("failed to restore the revision as latest")));
			TestTrue(TEXT("Raises the provider's reason"), Raised.Contains(TEXT("locked files")));
			TestTrue(TEXT("Raises the files checked out by other users"), Raised.Contains(LockedFile));
		});
	});

	Describe(TEXT("LoadAssetRevision"), [this]()
	{
		It(TEXT("Errors on empty AssetPath"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TEXT(""), TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing asset"), Result->Error.Contains(TEXT("asset does not exist")));
		});

		It(TEXT("Errors on a nonexistent asset path"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(
				USourceControlHelpers::LoadAssetRevision(TEXT("/Game/DoesNotExist/NoSuchAsset"), TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing asset"), Result->Error.Contains(TEXT("asset does not exist")));
		});

		It(TEXT("Errors when source control is off"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"), Result->Error.Contains(SourceControlOffAction));
		});

		It(TEXT("Errors when async dispatch fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bAsyncDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the history query failure"), Result->Error.Contains(TEXT("failed to query source control history")));
		});

		It(TEXT("Errors when the async operation fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bAsyncOperationFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions query failure"),
				Result->Error.Contains(TEXT("failed to query source control history")));
		});

		It(TEXT("Fails once when the provider fails the operation and also fails the dispatch"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bAsyncOperationFailsAndDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TestAssetPath));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions query failure"),
				Result->Error.Contains(TEXT("failed to query source control history")));
		});

		It(TEXT("Errors when the file has no history"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions no checked-in version"), Result->Error.Contains(TEXT("no checked-in version")));
		});

		It(TEXT("Includes the provider's error messages when the async operation fails"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bAsyncOperationFails = true;
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no") };
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error includes the provider's message"), Result->Error.Contains(TEXT("p4 says no")));
		});

		It(TEXT("Errors when the requested revision is not in history"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}
			FFakeSourceControlStateData StateData;
			StateData.History.Add({ FString(), TEXT("2") });
			StateData.History.Add({ FString(), TEXT("1") });
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("99")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions revision '99'"), Result->Error.Contains(TEXT("revision '99' not found")));
		});

		It(TEXT("Returns the loaded asset's path on success"), [this]()
		{
			// The fake cannot produce revision bytes, so its Get() points at the asset's own file on disk,
			// which USourceControlHelpers::LoadPackageForDiff loads as a normal package.
			FScopedFakeSourceControl Scoped;
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			if (!TestFalse(TEXT("PackageFilename resolves the asset path"), LocalPath.IsEmpty()))
			{
				return;
			}

			FFakeSourceControlStateData StateData;
			FFakeAssetRevisionData Revision;
			Revision.Revision = TEXT("1");
			Revision.MockGetFilePath = LocalPath;
			StateData.History.Add(MoveTemp(Revision));
			Scoped.GetFake().SetStateFor(LocalPath, MoveTemp(StateData));

			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::LoadAssetRevision(TestAssetPath, TEXT("")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Value names the loaded asset"), Result->Value.Contains(TestAssetPath));
		});
	});

	Describe(TEXT("LoadAssetFromFile"), [this]()
	{
		It(TEXT("Loads a copy of an asset file and returns its temporary object path"), [this]()
		{
			const FString LocalPath = USourceControlHelpers::PackageFilename(TestAssetPath);
			FString LoadedPath;
			ExpectNoneRaised([&LocalPath, &LoadedPath, AssetPath = TestAssetPath]()
			{
				LoadedPath = USourceControlHelpers::LoadAssetFromFile(LocalPath, AssetPath);
			});
			TestTrue(TEXT("Path is a temporary package"), LoadedPath.StartsWith(TEXT("/Temp/")));
			TestTrue(TEXT("Asset is loaded"), FindObject<UObject>(nullptr, *LoadedPath) != nullptr);
		});

		It(TEXT("Raises when the file extension is not a package extension"), [this]()
		{
			ExpectRaised(TEXT("is not a .uasset or .umap file"), []()
			{
				USourceControlHelpers::LoadAssetFromFile(TEXT("C:/Temp/NotAnAsset.txt"), FString());
			});
		});

		It(TEXT("Raises when the file does not exist"), [this]()
		{
			ExpectRaised(TEXT("file does not exist"), []()
			{
				USourceControlHelpers::LoadAssetFromFile(TEXT("C:/Temp/DoesNotExist.uasset"), FString());
			});
		});
	});

	Describe(TEXT("SubmitChangelist"), [this]()
	{
		// The editor may already have a real Submit Tool bound to the submit override. Swap in
		// the test's delegate (or none) for each test and restore the original afterwards.
		BeforeEach([this]()
		{
			SavedSubmitOverride = ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate;
			ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate.Unbind();
			SubmitOverrideCalls.Reset();
			SubmitOverrideReply = FSubmitOverrideReply::Handled;
			ValidationScope = MakeUnique<FScopedFakeChangelistValidation>(EDataValidationResult::Valid);
		});

		AfterEach([this]()
		{
			ValidationScope.Reset();
			ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate = SavedSubmitOverride;
		});

		auto BindSubmitOverride = [this]()
		{
			ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate.BindLambda(
				[this](const SSubmitOverrideParameters& Parameters)
				{
					SubmitOverrideCalls.Add(Parameters);
					return SubmitOverrideReply;
				});
		};

		It(TEXT("Errors when source control is off"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().bIsEnabled = false;
			BindSubmitOverride();
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says where to turn it on"),
				Result->Error.Contains(SourceControlOffAction));
			TestEqual(TEXT("Submit override not called"), SubmitOverrideCalls.Num(), 0);
		});

		It(TEXT("Errors when the changelist does not exist"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			BindSubmitOverride();
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions missing changelist"), Result->Error.Contains(TEXT("changelist does not exist")));
			TestEqual(TEXT("Submit override not called"), SubmitOverrideCalls.Num(), 0);
		});

		It(TEXT("Errors when the changelists cannot be refreshed"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Scoped.GetFake().bSyncOperationFails = true;
			BindSubmitOverride();
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the refresh"),
				Result->Error.Contains(TEXT("failed to refresh the pending changelists")));
			TestEqual(TEXT("Submit override not called"), SubmitOverrideCalls.Num(), 0);
		});

		It(TEXT("Errors when the changelist has no files"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			FFakeChangelistData Data{ TEXT("111"), TEXT("desc") };
			Data.NumFiles = 0;
			Scoped.GetFake().AddChangelist(MoveTemp(Data));
			BindSubmitOverride();
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions no files"), Result->Error.Contains(TEXT("no files to submit")));
			TestEqual(TEXT("Submit override not called"), SubmitOverrideCalls.Num(), 0);
		});

		It(TEXT("Errors when no validator is registered"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			BindSubmitOverride();
			ValidationScope.Reset();
			FScopedFakeChangelistValidation NoValidation;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions the missing validator"), Result->Error.Contains(TEXT("no changelist validator is registered")));
			TestEqual(TEXT("Submit override not called"), SubmitOverrideCalls.Num(), 0);
		});

		It(TEXT("Errors when the submit override reports an error"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			SubmitOverrideReply = FSubmitOverrideReply::Error;
			BindSubmitOverride();
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions failure to start"), Result->Error.Contains(TEXT("failed to start")));
			TestEqual(TEXT("Nothing submitted"), Scoped.GetFake().LastSubmittedChangelistId, FString());
		});

		It(TEXT("Passes the changelist and its description to the submit override"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("Fix the thing") });
			BindSubmitOverride();
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Reports the changelist is not yet submitted"), Result->Value.Contains(TEXT("not submitted yet")));
			TestEqual(TEXT("Not submitted directly"), Scoped.GetFake().LastSubmittedChangelistId, FString());
			if (!TestEqual(TEXT("Submit override called once"), SubmitOverrideCalls.Num(), 1))
			{
				return;
			}
			const SSubmitOverrideParameters& Parameters = SubmitOverrideCalls[0];
			TestEqual(TEXT("Description"), Parameters.Description, FString(TEXT("Fix the thing")));
			if (TestTrue(TEXT("Submits by changelist identifier"), Parameters.ToSubmit.HasSubtype<FString>()))
			{
				TestEqual(TEXT("Identifier"), Parameters.ToSubmit.GetSubtype<FString>(), FString(TEXT("111")));
			}
		});

		It(TEXT("Submits directly when no submit override is registered"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("Fix the thing") });
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestTrue(TEXT("Reports the changelist as submitted"), Result->Value.Contains(TEXT("Submitted changelist 111")));
			TestEqual(TEXT("Submitted changelist"), Scoped.GetFake().LastSubmittedChangelistId, FString(TEXT("111")));
			TestTrue(TEXT("Submitted description starts with the changelist description"), Scoped.GetFake().LastSubmittedDescription.StartsWith(TEXT("Fix the thing")));
		});

		It(TEXT("Submits directly when the submit override does not support the provider"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("Fix the thing") });
			SubmitOverrideReply = FSubmitOverrideReply::ProviderNotSupported;
			BindSubmitOverride();
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestEqual(TEXT("No error"), Result->Error, FString());
			TestEqual(TEXT("Submit override was tried"), SubmitOverrideCalls.Num(), 1);
			TestEqual(TEXT("Submitted changelist"), Scoped.GetFake().LastSubmittedChangelistId, FString(TEXT("111")));
		});

		It(TEXT("Errors on a direct submit when the changelist has no description"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("") });
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions description"), Result->Error.Contains(TEXT("has no description")));
			TestEqual(TEXT("Nothing submitted"), Scoped.GetFake().LastSubmittedChangelistId, FString());
		});

		It(TEXT("Errors with the validation errors and does not call the submit override when validation fails"), [this, BindSubmitOverride]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			BindSubmitOverride();
			ValidationScope.Reset();
			ValidationScope = MakeUnique<FScopedFakeChangelistValidation>(
				EDataValidationResult::Invalid, TArray<FText>{ FText::FromString(ValidatorErrorText) });
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says validation failed"), Result->Error.Contains(TEXT("did not pass validation")));
			TestTrue(TEXT("Error includes the validator's message"), Result->Error.Contains(ValidatorErrorText));
			TestEqual(TEXT("Submit override not called"), SubmitOverrideCalls.Num(), 0);
			TestEqual(TEXT("Nothing submitted"), Scoped.GetFake().LastSubmittedChangelistId, FString());
		});

		It(TEXT("Errors with the validation errors and does not submit directly when validation fails"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			ValidationScope.Reset();
			ValidationScope = MakeUnique<FScopedFakeChangelistValidation>(
				EDataValidationResult::Invalid, TArray<FText>{ FText::FromString(ValidatorErrorText) });
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error says validation failed"), Result->Error.Contains(TEXT("did not pass validation")));
			TestTrue(TEXT("Error includes the validator's message"), Result->Error.Contains(ValidatorErrorText));
			TestEqual(TEXT("Nothing submitted"), Scoped.GetFake().LastSubmittedChangelistId, FString());
		});

		It(TEXT("Includes the provider's error messages when a direct submit fails"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Scoped.GetFake().bAsyncOperationFails = true;
			Scoped.GetFake().FailureErrorMessages = { INVTEXT("p4 says no"), INVTEXT("resolve required") };
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions submit failure"), Result->Error.Contains(TEXT("failed to submit")));
			TestTrue(TEXT("Error includes the first provider message"), Result->Error.Contains(TEXT("p4 says no")));
			TestTrue(TEXT("Error includes the second provider message"), Result->Error.Contains(TEXT("resolve required")));
		});

		It(TEXT("Errors on a direct submit when async dispatch fails"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Scoped.GetFake().bAsyncDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions submit failure"), Result->Error.Contains(TEXT("failed to submit")));
		});

		It(TEXT("Fails once when the provider fails the check-in and also fails the dispatch"), [this]()
		{
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Scoped.GetFake().bAsyncOperationFailsAndDispatchFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions submit failure"), Result->Error.Contains(TEXT("failed to submit")));
		});

		It(TEXT("Errors on a direct submit when the check-in fails"), [this]()
		{
			if (!IsAssetRegistryIdle())
			{
				return;
			}
			FScopedFakeSourceControl Scoped;
			Scoped.GetFake().AddChangelist({ TEXT("111"), TEXT("desc") });
			Scoped.GetFake().bAsyncOperationFails = true;
			TStrongObjectPtr<UAsyncFunctionResultString> Result(USourceControlHelpers::SubmitChangelist(TEXT("111")));
			TestTrue(TEXT("Completed"), Result->bIsComplete);
			TestTrue(TEXT("Error mentions submit failure"), Result->Error.Contains(TEXT("failed to submit")));
			TestEqual(TEXT("Nothing submitted"), Scoped.GetFake().LastSubmittedChangelistId, FString());
		});
	});
#endif
}

#endif  // WITH_DEV_AUTOMATION_TESTS
