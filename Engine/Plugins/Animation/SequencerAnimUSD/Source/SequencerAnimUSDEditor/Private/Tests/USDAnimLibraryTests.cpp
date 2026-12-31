// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Containers/Set.h"
#include "Editor.h"
#include "HAL/FileManager.h"
#include "LevelSequence.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "MovieScene.h"
#include "MovieSceneBindingProxy.h"
#include "SequencerAnimUSDLibrary.h"
#include "Tests/USDAnimTestPermissionProvider.h"
#include "Tests/USDAnimTestUtils.h"
#include "ToolsetCore/ToolsetProvider.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "USDAnimControlNameMap.h"
#include "USDAnimOptions.h"
#include "USDAnimTypes.h"
#include "USDAnimWriter.h"

namespace UE::SequencerAnimUSD::Tests::LibraryTestsPrivate
{
	/** One character with no tracks, exported from a 30 fps sequence over one second. */
	FUSDAnimFile MakeMinimalFile()
	{
		FUSDAnimFile File;
		File.Header.SequencePath = TEXT("/Game/Automation/SequencerAnimUSD/Errors.Errors");
		File.Header.SequenceName = TEXT("Errors");
		File.Header.DisplayRate = FFrameRate(30, 1);
		File.Header.TickResolution = FFrameRate(24000, 1);
		File.Header.PlaybackStart = 0;
		File.Header.PlaybackEnd = 24000;
		File.Header.ExportStart = 0;
		File.Header.ExportEnd = 24000;
		FUSDAnimCharacter& Character = File.Characters.AddDefaulted_GetRef();
		Character.BindingGuid = FGuid::NewGuid();
		Character.BindingName = TEXT("USDAnimErrorsHero");
		Character.ActorLabel = TEXT("USDAnimErrorsHero");
		Character.Components.AddDefaulted();
		return File;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDAIToolsSurfaceTest,
	"Plugins.SequencerAnimUSD.AITools.Surface",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/** Every library function is a static, Python-only MCP tool with its access mode, hidden from a restricted permission provider. */
bool FSequencerAnimUSDAIToolsSurfaceTest::RunTest(const FString& Parameters)
{
	const UClass* LibraryClass = USequencerAnimUSDLibrary::StaticClass();
	TestTrue(TEXT("The library is a toolset provider"), LibraryClass->ImplementsInterface(UToolsetProvider::StaticClass()));

	const TSet<FName> ReadTools = { "PreviewUSDAnimImport", "ReadUSDAnimHeader", "ValidateUSDAnimFile", "LoadUSDAnimControlNameMap" };
	const TSet<FName> WriteTools = { "ExportAnimToUSD", "ExportAnimToUSDAsync", "ImportAnimFromUSD", "ImportAnimFromUSDAsync", "SaveUSDAnimControlNameMap" };
	int32 NumTools = 0;
	for (TFieldIterator<UFunction> Function(LibraryClass, EFieldIteratorFlags::ExcludeSuper); Function; ++Function)
	{
		const FName Name = Function->GetFName();
		if (!Function->HasAnyFunctionFlags(FUNC_BlueprintCallable) && !Function->HasMetaData(TEXT("PythonCallable")))
		{
			continue;
		}
		++NumTools;
		TestTrue(FString::Printf(TEXT("%s is Python callable"), *Name.ToString()), Function->HasMetaData(TEXT("PythonCallable")));
		TestFalse(FString::Printf(TEXT("%s adds no Blueprint surface"), *Name.ToString()), Function->HasAnyFunctionFlags(FUNC_BlueprintCallable));
		TestTrue(FString::Printf(TEXT("%s is an AI tool"), *Name.ToString()), Function->HasMetaData(TEXT("AICallable")));
		TestTrue(FString::Printf(TEXT("%s uses static dispatch"), *Name.ToString()), Function->HasAnyFunctionFlags(FUNC_Static));
		const bool bRead = ReadTools.Contains(Name);
		TestTrue(FString::Printf(TEXT("%s is a known tool"), *Name.ToString()), bRead || WriteTools.Contains(Name));
		TestEqual(FString::Printf(TEXT("%s access mode"), *Name.ToString()), Function->GetMetaData(TEXT("AIAccessMode")),
			bRead ? FString(TEXT("Read")) : FString(TEXT("Write")));
	}
	TestEqual(TEXT("AI tool count"), NumTools, ReadTools.Num() + WriteTools.Num());

	// Every tool takes a native file path
	const TStrongObjectPtr<USequencerAnimUSDTestPermissionProvider> Provider(NewObject<USequencerAnimUSDTestPermissionProvider>());
	const UObject* Library = GetDefault<USequencerAnimUSDLibrary>();
	TestFalse(TEXT("An unrestricted provider gets the tools"), IToolsetProvider::Execute_IsToolsetHidden(Library, Provider.Get()));
	Provider->bRestricted = true;
	TestTrue(TEXT("A restricted provider gets none of them"), IToolsetProvider::Execute_IsToolsetHidden(Library, Provider.Get()));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDAIToolsErrorsTest,
	"Plugins.SequencerAnimUSD.AITools.Errors",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Reads a valid file's header and validates it without raising, then checks that each library function raises on failure: a null
 * sequence, a missing file, a USD file without a SequencerAnimUSD header, nothing to export, and no binding to import onto. Validating
 * that USD file returns its error instead. The async functions fail their result instead of raising.
 */
bool FSequencerAnimUSDAIToolsErrorsTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::LibraryTestsPrivate;

	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	TestNotNull(TEXT("Editor world"), World);
	if (!World)
	{
		return false;
	}
	const TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient));
	Sequence->Initialize();
	ULevelSequence* LevelSequence = Sequence.Get();

	const FString ValidPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDErrors-"), TEXT(".usda"));
	const FString ForeignPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDForeign-"), TEXT(".usda"));
	const FString ExportPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDExport-"), TEXT(".usda"));
	const FString MissingPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDMissing-"), TEXT(".usda"));
	ON_SCOPE_EXIT
	{
		for (const FString* Path : { &ValidPath, &ForeignPath, &ExportPath })
		{
			IFileManager::Get().Delete(**Path);
		}
	};
	FUSDAnimMessages WriteMessages;
	if (!TestTrue(TEXT("A SequencerAnimUSD file is written"), WriteFile(MakeMinimalFile(), ValidPath, WriteMessages))
		|| !TestTrue(TEXT("A plain USD file is written"), FFileHelper::SaveStringToFile(TEXT("#usda 1.0\n"), *ForeignPath)))
	{
		return false;
	}

	const TArray<FMovieSceneBindingProxy> NoBindings;
	const TArray<FUSDAnimCharacterTarget> NoTargets;
	const FUSDAnimExportOptions ExportOptions;
	const FUSDAnimImportOptions SelectedOptions;
	FUSDAnimImportOptions MatchOptions;
	MatchOptions.Target = EUSDAnimImportTarget::Match;

	const auto TestRaises = [this](const TCHAR* What, const FString& Expected, TFunctionRef<void()> Call)
	{
		const TArray<FString> Errors = CaptureScriptErrors(Call);
		if (!TestTrue(FString::Printf(TEXT("%s raises"), What), Errors.Num() == 1 && Errors[0].Contains(Expected)))
		{
			AddInfo(FString::Printf(TEXT("Expected one error containing '%s'; got [%s]"), *Expected, *FString::Join(Errors, TEXT(" | "))));
		}
	};

	FUSDAnimHeader Header;
	const TArray<FString> HeaderErrors = CaptureScriptErrors([&Header, &ValidPath]()
	{
		Header = USequencerAnimUSDLibrary::ReadUSDAnimHeader(ValidPath);
	});
	TestTrue(TEXT("Reading a valid file's header raises nothing"), HeaderErrors.IsEmpty());
	TestEqual(TEXT("The header has the file's sequence"), Header.SequenceName, FString(TEXT("Errors")));

	TestRaises(TEXT("ReadUSDAnimHeader of a missing file"), TEXT("ReadUSDAnimHeader: "), [&MissingPath]()
	{
		USequencerAnimUSDLibrary::ReadUSDAnimHeader(MissingPath);
	});
	TestRaises(TEXT("ReadUSDAnimHeader of a USD file without a header"), TEXT("SequencerAnimUSD header"), [&ForeignPath]()
	{
		USequencerAnimUSDLibrary::ReadUSDAnimHeader(ForeignPath);
	});

	FUSDAnimMessages ValidMessages;
	FUSDAnimMessages ForeignMessages;
	const TArray<FString> ValidateErrors = CaptureScriptErrors([&ValidMessages, &ForeignMessages, &ValidPath, &ForeignPath]()
	{
		ValidMessages = USequencerAnimUSDLibrary::ValidateUSDAnimFile(ValidPath);
		ForeignMessages = USequencerAnimUSDLibrary::ValidateUSDAnimFile(ForeignPath);
	});
	TestTrue(TEXT("Validating files that open raises nothing"), ValidateErrors.IsEmpty());
	TestNoMessages(*this, TEXT("Validating a valid file"), ValidMessages);
	TestTrue(TEXT("Validating a USD file without a header returns that error"), ForeignMessages.Errors.Num() == 1
		&& ForeignMessages.Errors[0].Contains(TEXT("SequencerAnimUSD header")));
	TestRaises(TEXT("ValidateUSDAnimFile of a missing file"), TEXT("ValidateUSDAnimFile: "), [&MissingPath]()
	{
		USequencerAnimUSDLibrary::ValidateUSDAnimFile(MissingPath);
	});

	TestRaises(TEXT("ExportAnimToUSD without a sequence"), TEXT("ExportAnimToUSD: The level sequence is null"), [World, &NoBindings, &ExportPath, &ExportOptions]()
	{
		USequencerAnimUSDLibrary::ExportAnimToUSD(World, nullptr, NoBindings, ExportPath, ExportOptions);
	});
	TestRaises(TEXT("ExportAnimToUSD without bindings"), TEXT("ExportAnimToUSD: None of the bindings"), [World, LevelSequence, &NoBindings, &ExportPath, &ExportOptions]()
	{
		USequencerAnimUSDLibrary::ExportAnimToUSD(World, LevelSequence, NoBindings, ExportPath, ExportOptions);
	});

	TestRaises(TEXT("ImportAnimFromUSD without a sequence"), TEXT("ImportAnimFromUSD: The level sequence is null"), [World, &NoBindings, &NoTargets, &ValidPath, &SelectedOptions]()
	{
		USequencerAnimUSDLibrary::ImportAnimFromUSD(World, nullptr, NoBindings, NoTargets, ValidPath, SelectedOptions);
	});
	TestRaises(TEXT("ImportAnimFromUSD of a missing file"), TEXT("ImportAnimFromUSD: "), [World, LevelSequence, &NoBindings, &NoTargets, &MissingPath, &SelectedOptions]()
	{
		USequencerAnimUSDLibrary::ImportAnimFromUSD(World, LevelSequence, NoBindings, NoTargets, MissingPath, SelectedOptions);
	});
	TestRaises(TEXT("ImportAnimFromUSD with no bindings selected"), TEXT("ImportAnimFromUSD: No target bindings"), [World, LevelSequence, &NoBindings, &NoTargets, &ValidPath, &SelectedOptions]()
	{
		USequencerAnimUSDLibrary::ImportAnimFromUSD(World, LevelSequence, NoBindings, NoTargets, ValidPath, SelectedOptions);
	});
	TestRaises(TEXT("ImportAnimFromUSD with nothing to pair with"), TEXT("ImportAnimFromUSD: None of the file's characters"), [World, LevelSequence, &NoBindings, &NoTargets, &ValidPath, &MatchOptions]()
	{
		USequencerAnimUSDLibrary::ImportAnimFromUSD(World, LevelSequence, NoBindings, NoTargets, ValidPath, MatchOptions);
	});

	TestRaises(TEXT("PreviewUSDAnimImport without a sequence"), TEXT("PreviewUSDAnimImport: The level sequence is null"), [World, &NoBindings, &NoTargets, &ValidPath, &SelectedOptions]()
	{
		USequencerAnimUSDLibrary::PreviewUSDAnimImport(World, nullptr, NoBindings, NoTargets, ValidPath, SelectedOptions);
	});
	TestRaises(TEXT("PreviewUSDAnimImport of a USD file without a header"), TEXT("PreviewUSDAnimImport: "), [World, LevelSequence, &NoBindings, &NoTargets, &ForeignPath, &SelectedOptions]()
	{
		USequencerAnimUSDLibrary::PreviewUSDAnimImport(World, LevelSequence, NoBindings, NoTargets, ForeignPath, SelectedOptions);
	});

	// The async functions fail their result instead of raising
	USequencerAnimUSDAsyncResult* ExportResult = nullptr;
	USequencerAnimUSDAsyncResult* ImportResult = nullptr;
	const TArray<FString> AsyncErrors = CaptureScriptErrors([World, &NoBindings, &NoTargets, &ExportPath, &ValidPath, &ExportOptions, &SelectedOptions, &ExportResult, &ImportResult]()
	{
		ExportResult = USequencerAnimUSDLibrary::ExportAnimToUSDAsync(World, nullptr, NoBindings, ExportPath, ExportOptions);
		ImportResult = USequencerAnimUSDLibrary::ImportAnimFromUSDAsync(World, nullptr, NoBindings, NoTargets, ValidPath, SelectedOptions);
	});
	TestTrue(TEXT("The async functions raise nothing"), AsyncErrors.IsEmpty());
	TestTrue(TEXT("ExportAnimToUSDAsync without a sequence fails its result"), ExportResult && ExportResult->bIsComplete
		&& ExportResult->Error.Contains(TEXT("ExportAnimToUSDAsync: The level sequence is null")));
	TestTrue(TEXT("ImportAnimFromUSDAsync without a sequence fails its result"), ImportResult && ImportResult->bIsComplete
		&& ImportResult->Error.Contains(TEXT("ImportAnimFromUSDAsync: The level sequence is null")));
	return true;
#else
	return true;
#endif // USE_USD_SDK
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDImportControlMapFilesTest,
	"Plugins.SequencerAnimUSD.Import.ControlMapFiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

/**
 * Writes a control name map file and reads it back, parses a hand-written map and broken ones, then saves and loads a map through the
 * library, which raises for a missing file.
 */
bool FSequencerAnimUSDImportControlMapFilesTest::RunTest(const FString& Parameters)
{
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;

	const FString FilePath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDControlMap-"), TEXT(".json"));
	const FString LibraryPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDControlMapLibrary-"), TEXT(".json"));
	const FString MissingPath = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSDControlMapMissing-"), TEXT(".json"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*FilePath);
		IFileManager::Get().Delete(*LibraryPath);
	};

	const TMap<FName, FName> Swap = { { FName(TEXT("hand_r_ctrl")), FName(TEXT("hand_l_ctrl")) }, { FName(TEXT("hand_l_ctrl")), FName(TEXT("hand_r_ctrl")) } };
	FUSDAnimMessages WriteMessages;
	if (!TestTrue(TEXT("The map file is written"), WriteControlNameMap(FilePath, Swap, WriteMessages)))
	{
		return false;
	}
	TMap<FName, FName> ReadMap;
	FUSDAnimMessages ReadMessages;
	TestTrue(TEXT("The map file reads back"), ReadControlNameMap(FilePath, ReadMap, ReadMessages));
	TestTrue(TEXT("It has the written entries"), ReadMap.OrderIndependentCompareEqual(Swap));
	TestNoMessages(*this, TEXT("Reading the map file"), ReadMessages);
	FString Text;
	TestTrue(TEXT("The map file loads as text"), FFileHelper::LoadFileToString(Text, *FilePath));
	TestTrue(TEXT("The file names its type"), Text.Contains(TEXT("\"type\": \"SequencerAnimUSDControlNameMap\"")));
	TestTrue(TEXT("The file has version 1"), Text.Contains(TEXT("\"version\": 1")));
	const int32 LeftEntry = Text.Find(TEXT("\"hand_l_ctrl\": "));
	const int32 RightEntry = Text.Find(TEXT("\"hand_r_ctrl\": "));
	TestTrue(TEXT("Entries are sorted by file control name"), LeftEntry != INDEX_NONE && RightEntry != INDEX_NONE && LeftEntry < RightEntry);

	{
		TMap<FName, FName> Map;
		FUSDAnimMessages Messages;
		TestTrue(TEXT("A map with only \"map\" parses"), ParseControlNameMap(TEXT("{\"map\": {\"a\": \"b\"}}"), TEXT("test map"), Map, Messages));
		TestTrue(TEXT("It has its entry"), Map.Num() == 1 && Map.FindRef(FName(TEXT("a"))) == FName(TEXT("b")));
		TestNoMessages(*this, TEXT("Parsing a map with only \"map\""), Messages);
	}
	const auto TestRejects = [this](const TCHAR* What, const TCHAR* JsonText, const TCHAR* ExpectedError)
	{
		TMap<FName, FName> Map = { { FName(TEXT("sentinel")), FName(TEXT("kept")) } };
		FUSDAnimMessages Messages;
		TestFalse(FString::Printf(TEXT("%s is rejected"), What), ParseControlNameMap(JsonText, TEXT("test map"), Map, Messages));
		if (!TestTrue(FString::Printf(TEXT("%s: the error says why"), What), Messages.Errors.Num() == 1 && Messages.Errors[0].Contains(ExpectedError)))
		{
			AddInfo(FString::Printf(TEXT("Errors: [%s]"), *FString::Join(Messages.Errors, TEXT(" | "))));
		}
		TestTrue(FString::Printf(TEXT("%s: the map is unchanged"), What), Map.Num() == 1 && Map.Contains(FName(TEXT("sentinel"))));
	};
	TestRejects(TEXT("Text that isn't JSON"), TEXT("not json"), TEXT("isn't JSON"));
	TestRejects(TEXT("A file without \"map\""), TEXT("{\"type\": \"SequencerAnimUSDControlNameMap\"}"), TEXT("has no \"map\" object"));
	TestRejects(TEXT("A file of another type"), TEXT("{\"type\": \"Other\", \"map\": {}}"), TEXT("isn't a control name map"));
	TestRejects(TEXT("A newer version"), TEXT("{\"version\": 2, \"map\": {}}"), TEXT("newer than"));
	{
		TMap<FName, FName> Map;
		FUSDAnimMessages Messages;
		TestTrue(TEXT("A map with bad values parses"), ParseControlNameMap(TEXT("{\"map\": {\"a\": 1, \"b\": \"\", \"c\": \"d\"}}"), TEXT("test map"), Map, Messages));
		TestTrue(TEXT("Only the entry with a name stays"), Map.Num() == 1 && Map.FindRef(FName(TEXT("c"))) == FName(TEXT("d")));
		TestTrue(TEXT("Each bad value is a warning"), Messages.Warnings.Num() == 2 && Messages.Warnings[0].Contains(TEXT("is skipped"))
			&& Messages.Warnings[1].Contains(TEXT("is skipped")));
	}

	TMap<FName, FName> Loaded;
	const TArray<FString> LibraryErrors = CaptureScriptErrors([&Swap, &Loaded, &LibraryPath]()
	{
		USequencerAnimUSDLibrary::SaveUSDAnimControlNameMap(LibraryPath, Swap);
		Loaded = USequencerAnimUSDLibrary::LoadUSDAnimControlNameMap(LibraryPath);
	});
	TestTrue(TEXT("Saving and loading through the library raises nothing"), LibraryErrors.IsEmpty());
	TestTrue(TEXT("The library loads the map it saved"), Loaded.OrderIndependentCompareEqual(Swap));
	const TArray<FString> MissingErrors = CaptureScriptErrors([&MissingPath]()
	{
		USequencerAnimUSDLibrary::LoadUSDAnimControlNameMap(MissingPath);
	});
	if (!TestTrue(TEXT("Loading a missing map file raises once"), MissingErrors.Num() == 1 && MissingErrors[0].Contains(TEXT("LoadUSDAnimControlNameMap: "))))
	{
		AddInfo(FString::Printf(TEXT("Errors: [%s]"), *FString::Join(MissingErrors, TEXT(" | "))));
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
