// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#include "Import/MetaHumanImport.h"
#include "Import/MetaHumanImportLayout.h"
#include "Import/MetaHumanImportPreflight.h"
#include "MetaHumanAssetReport.h"
#include "MetaHumanTypes.h"
#include "MetaHumanTypesEditor.h"
#include "ProjectUtilities/MetaHumanAssetManager.h"

#include "Animation/Skeleton.h"
#include "CoreGlobals.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SkeletalMesh.h"
#include "FileUtilities/ZipArchiveReader.h"
#include "FileUtilities/ZipArchiveWriter.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "Interfaces/IPluginManager.h"
#include "JsonObjectConverter.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "ReferenceSkeleton.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SkeletalMeshEngineData.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/Package.h"
#include "UObject/PackageFileSummary.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace UE::MetaHuman::ImportTest
{
/** A file to add to a fixture archive. Unlisted files are in the archive but missing from FileList.json. */
struct FFixtureFile
{
	FString Path;
	TArray<uint8> Bytes;
	bool bListed = true;
};

void AddTextFile(FZipArchiveWriter& Writer, const FString& Name, const FString& Text)
{
	FTCHARToUTF8 Utf8(*Text);
	Writer.AddFile(Name, MakeArrayView(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length()), FDateTime::Now());
}

TArray<uint8> ToBytes(const FString& Text)
{
	FTCHARToUTF8 Utf8(*Text);
	return TArray<uint8>(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
}

/** Saves Package to a file under Directory and reads the bytes back, as an exporter would bundle it. */
bool SavePackageBytes(UPackage* Package, UObject* Asset, const FString& Directory, TArray<uint8>& OutBytes)
{
	const FString Filename = Directory / Asset->GetName() + TEXT(".uasset");
	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
	return UPackage::SavePackage(Package, Asset, *Filename, SaveArgs) && FFileHelper::LoadFileToArray(OutBytes, *Filename);
}

/**
 * Saves a harmless skeletal mesh package with a single bone. A bone name lands in the package name table, which is
 * what capability detection reads, so BoneName can make the package look like it references a function.
 */
bool SaveMeshFixture(const FString& PackageName, const FString& BoneName, const FString& Directory, TArray<uint8>& OutBytes)
{
	const FString AssetName = FPackageName::GetShortName(PackageName);
	// A fixture from an earlier run stays findable until garbage collection; move it aside so this run starts clean.
	if (UPackage* StalePackage = FindPackage(nullptr, *PackageName))
	{
		StalePackage->Rename(*MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/StaleMetaHumanFixture")).ToString(), nullptr, REN_DontCreateRedirectors | REN_NonTransactional);
	}
	UPackage* Package = CreatePackage(*PackageName);
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(Package, *AssetName, RF_Public | RF_Standalone);
	USkeleton* Skeleton = NewObject<USkeleton>(Package, *(TEXT("SKEL_") + AssetName), RF_Public | RF_Standalone);
	ON_SCOPE_EXIT
	{
		Mesh->ClearFlags(RF_Standalone);
		Skeleton->ClearFlags(RF_Standalone);
		Package->MarkAsGarbage();
	};
	{
		FReferenceSkeletonModifier MeshSkeleton(Mesh->GetRefSkeleton(), Skeleton);
		MeshSkeleton.Add(FMeshBoneInfo(*BoneName, BoneName, INDEX_NONE), FTransform::Identity);
	}
	{
		FReferenceSkeletonModifier SkeletonBones(Skeleton);
		SkeletonBones.Add(FMeshBoneInfo(*BoneName, BoneName, INDEX_NONE), FTransform::Identity);
	}
	Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
	return SavePackageBytes(Package, Mesh, Directory, OutBytes);
}

/** Writes a single-item skeletal clothing archive whose root package is DependentPackages[0]. */
void WriteSingleItemArchive(const FString& Filename, const TArray<FString>& DependentPackages, const TArray<FFixtureFile>& Files)
{
	FString Dependencies;
	for (const FString& Package : DependentPackages)
	{
		Dependencies += (Dependencies.IsEmpty() ? TEXT("\"") : TEXT(",\"")) + Package + TEXT("\"");
	}
	FString Listing;
	for (const FFixtureFile& File : Files)
	{
		if (File.bListed)
		{
			Listing += FString::Printf(TEXT("%s{\"path\":\"%s\",\"version\":\"0.0\"}"), Listing.IsEmpty() ? TEXT("") : TEXT(","), *File.Path);
		}
	}
	FZipArchiveWriter Writer(FPlatformFileManager::Get().GetPlatformFile().OpenWrite(*Filename));
	AddTextFile(Writer, TEXT("Manifest.json"), FString::Printf(
		TEXT("{\"name\":\"%s\",\"assetType\":\"SkeletalClothing\",\"dependentPackages\":[%s]}"),
		*FPackageName::GetShortName(DependentPackages[0]),
		*Dependencies));
	AddTextFile(Writer, TEXT("FileList.json"), FString::Printf(TEXT("{\"files\":[%s]}"), *Listing));
	for (const FFixtureFile& File : Files)
	{
		Writer.AddFile(File.Path, File.Bytes, FDateTime::Now());
	}
}

/** Creates a temporary directory for a test's fixtures. */
FString MakeTempDirectory(const TCHAR* Prefix)
{
	const FString Directory = FPaths::CreateTempFilename(*FPaths::ProjectSavedDir(), Prefix, TEXT(""));
	IFileManager::Get().MakeDirectory(*Directory, true);
	return Directory;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPathPolicyTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPathPolicy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPathPolicyTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	for (const TCHAR* Path : {TEXT("."), TEXT(".."), TEXT("../A.uasset"), TEXT("A/../B.uasset"), TEXT("A//B.uasset"),
		TEXT("/A.uasset"), TEXT("A\\B.uasset"), TEXT("C:A.uasset"), TEXT("NUL.uasset"), TEXT("COM1.uasset"),
		TEXT("A./B.uasset"), TEXT("A /B.uasset"), TEXT("A/CON/B.uasset"), TEXT("A/\nB.uasset")})
	{
		TestFalse(Path, ImportPolicy::IsSafeRelativePath(Path));
	}
	TestTrue(TEXT("Ordinary asset path"), ImportPolicy::IsSafeRelativePath(TEXT("Ada/Face/SK_Ada.uasset")));
	TestTrue(TEXT("Standalone editor packages"), ImportPolicy::IsPermittedFile(TEXT("Ada/SK_Ada.uasset"), TEXT("Ada"), true));
	TestTrue(TEXT("Exact assembly DNA path"), ImportPolicy::IsPermittedFile(TEXT("Ada/SourceAssets/Ada.dna"), TEXT("Ada"), true));
	TestTrue(TEXT("Common version file"), ImportPolicy::IsPermittedFile(TEXT("Common/VersionInfo.txt"), TEXT("Ada"), true));
	for (const TCHAR* Path : {TEXT("Ada/Other.dna"), TEXT("Ada/init_unreal.py"), TEXT("Python/init_unreal.py"), TEXT("Ada/A.dll"),
		TEXT("Ada/A.umap"), TEXT("Ada/A.uexp"), TEXT("Ada/A.ubulk"), TEXT("Ada/Other.txt"), TEXT("Ada/A.UASSET")})
	{
		TestFalse(Path, ImportPolicy::IsPermittedFile(Path, TEXT("Ada"), true));
	}
	TestFalse(TEXT("DNA not part of clothing bundles"), ImportPolicy::IsPermittedFile(TEXT("Ada/SourceAssets/Ada.dna"), TEXT("Ada"), false));
	TestTrue(TEXT("Utility class excluded"), ImportPolicy::IsEditorExecutable(TEXT("/Script/Blutility.EditorUtilityBlueprint")));
	TestFalse(TEXT("Actor blueprints not blanket rejected"), ImportPolicy::IsEditorExecutable(TEXT("/Script/Engine.Blueprint")));
	TestTrue(TEXT("Three-part MetaHuman version"), ImportPolicy::IsValidMetaHumanVersion(TEXT("1.2.3")));
	for (const TCHAR* Version : {TEXT("invalid"), TEXT("1.2"), TEXT("1.2.3.4"), TEXT("1..3"), TEXT("1.2."), TEXT("-1.2.3"), TEXT("1.2.x"), TEXT("123456.0.0")})
	{
		TestFalse(Version, ImportPolicy::IsValidMetaHumanVersion(Version));
	}
	TestFalse(TEXT("Missing startup tag"), ImportPolicy::IsBlockedStartupValue(nullptr));
	const FString FalseValue(TEXT("False"));
	TestFalse(TEXT("Explicit disabled startup"), ImportPolicy::IsBlockedStartupValue(&FalseValue));
	for (const TCHAR* RawValue : {TEXT("True"), TEXT("1"), TEXT(""), TEXT("Unknown")})
	{
		const FString Value(RawValue);
		TestTrue(TEXT("Startup enabled or unknown always blocked"), ImportPolicy::IsBlockedStartupValue(&Value));
	}
	TestEqual(TEXT("Custom Python script node warns without Python module loading"),
		ImportPolicy::FindCapabilityWarnings(TEXT("Fixture"), {FName(TEXT("K2Node_ExecutePythonScript"))}).Num(), 1);
	TestEqual(TEXT("Python owner and function warn"),
		ImportPolicy::FindCapabilityWarnings(TEXT("Fixture"), {FName(TEXT("PythonScriptLibrary")), FName(TEXT("ExecutePythonCommand"))}).Num(), 1);
	TestEqual(TEXT("Unrelated function alone does not warn"),
		ImportPolicy::FindCapabilityWarnings(TEXT("Fixture"), {FName(TEXT("CreateAsset"))}).Num(), 0);
	TestEqual(TEXT("AssetTools owner and function warn"),
		ImportPolicy::FindCapabilityWarnings(TEXT("Fixture"), {FName(TEXT("AssetTools")), FName(TEXT("CreateAsset"))}).Num(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightRoundTripTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPreflightRoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightRoundTripTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	// Declined warnings must fail the import rather than wait on a confirmation dialog, however the test is run.
	UE::FUnattendedScriptScope UnattendedScript;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflight"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	const FString SourcePackage = TEXT("/Game/MetaHumanPreflightFixture/Source/SK_Preflight");
	const FString TargetRoot = TEXT("/Game/MetaHumanPreflightFixture/Target");
	TArray<uint8> AssetBytes;
	if (!TestTrue(TEXT("Save harmless native fixture"), SaveMeshFixture(SourcePackage, TEXT("root"), Directory, AssetBytes)))
	{
		return false;
	}
	const FString ArchiveFilename = Directory / TEXT("Fixture.mhpkg");
	WriteSingleItemArchive(ArchiveFilename, {SourcePackage}, {{TEXT("SK_Preflight.uasset"), AssetBytes}});

	const TSharedPtr<const FValidatedImportPlan> Plan = FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TargetRoot, false, nullptr);
	TestTrue(TEXT("Ordinary native package accepted without loading"), Plan.IsValid());
	TestNull(TEXT("Preflight did not load destination"), FindPackage(nullptr, *(TargetRoot / TEXT("SK_Preflight"))));
	if (Plan)
	{
		TestEqual(TEXT("One validated item"), Plan->GetItems().Num(), 1);
		TestEqual(TEXT("Validated root name"), Plan->GetItems()[0].Manifest.Name, FName(TEXT("SK_Preflight")));
	}
	{
		// Replacing an editor startup object is a dangerous operation: it is reported as a warning that must be
		// accepted, and once accepted nothing further blocks the import.
		const TCHAR* StartupSection = TEXT("/Script/Blutility.EditorUtilitySubsystem");
		const TCHAR* StartupKey = TEXT("StartupObjects");
		TArray<FString> PreviousStartupObjects;
		const bool bHadStartupObjects = GConfig->GetArray(StartupSection, StartupKey, PreviousStartupObjects, GEditorPerProjectIni) > 0;
		ON_SCOPE_EXIT
		{
			if (bHadStartupObjects)
			{
				GConfig->SetArray(StartupSection, StartupKey, PreviousStartupObjects, GEditorPerProjectIni);
			}
			else
			{
				GConfig->RemoveKey(StartupSection, StartupKey, GEditorPerProjectIni);
			}
		};
		TArray<FString> StartupObjects = PreviousStartupObjects;
		StartupObjects.Add(TargetRoot / TEXT("SK_Preflight.SK_Preflight"));
		GConfig->SetArray(StartupSection, StartupKey, StartupObjects, GEditorPerProjectIni);

		AddExpectedError(TEXT("capability warnings require explicit acceptance"), EAutomationExpectedErrorFlags::Contains, 0);
		TStrongObjectPtr<UMetaHumanAssetReport> DeclinedReport(NewObject<UMetaHumanAssetReport>());
		TestFalse(TEXT("Dangerous destination is not imported without acceptance"),
			FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TargetRoot, false, DeclinedReport.Get()).IsValid());
		TestFalse(TEXT("Dangerous destination is reported as a warning"), DeclinedReport->Warnings.IsEmpty());

		TStrongObjectPtr<UMetaHumanAssetReport> AcceptedReport(NewObject<UMetaHumanAssetReport>());
		const TSharedPtr<const FValidatedImportPlan> AcceptedPlan = FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TargetRoot, true, AcceptedReport.Get());
		TestTrue(TEXT("Accepted dangerous destination imports"), AcceptedPlan.IsValid());
		TestTrue(TEXT("Accepted plan still reports the warning"), AcceptedReport->HasWarnings());
		TestFalse(TEXT("The confirmation question is not part of the report"), AcceptedReport->GenerateRawReport().Contains(TEXT("Continue?")));
	}
	const FString InvalidArchiveFilename = Directory / TEXT("LateInvalid.mhpkg");
	{
		FZipArchiveWriter Writer(FPlatformFileManager::Get().GetPlatformFile().OpenWrite(*InvalidArchiveFilename));
		const FString Manifest = FString::Printf(TEXT("{\"name\":\"SK_Preflight\",\"assetType\":\"SkeletalClothing\",\"dependentPackages\":[\"%s\"]}"), *SourcePackage);
		AddTextFile(Writer, TEXT("Manifest.json"), Manifest);
		AddTextFile(Writer, TEXT("ArchiveContents.json"), TEXT("{\"containedArchives\":[\"First\",\"Last\"]}"));
		AddTextFile(Writer, TEXT("First/Manifest.json"), Manifest);
		AddTextFile(Writer, TEXT("First/FileList.json"), TEXT("{\"files\":[{\"path\":\"SK_Preflight.uasset\",\"version\":\"0.0\"}]}"));
		Writer.AddFile(TEXT("First/SK_Preflight.uasset"), AssetBytes, FDateTime::Now());
		AddTextFile(Writer, TEXT("Last/Manifest.json"), TEXT("{\"name\":\"..\",\"assetType\":\"SkeletalClothing\",\"dependentPackages\":[\"/Game/MetaHumanPreflightFixture/Source/Bad\"]}"));
		AddTextFile(Writer, TEXT("Last/FileList.json"), TEXT("{\"files\":[]}"));
	}
	AddExpectedError(TEXT("Invalid required manifest fields in Last/Manifest.json"), EAutomationExpectedErrorFlags::Contains, 0);
	const TSharedPtr<const FValidatedImportPlan> InvalidPlan = FValidatedImportPlan::Create(ImportPolicy::OpenArchive(InvalidArchiveFilename), TargetRoot, true, nullptr);
	TestFalse(TEXT("Invalid final item rejects entire archive despite warning consent"), InvalidPlan.IsValid());
	TestNull(TEXT("Valid first item was never loaded"), FindPackage(nullptr, *(TargetRoot / TEXT("SK_Preflight"))));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightScriptFileTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPreflightScriptFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightScriptFileTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	// Declined warnings must fail the import rather than wait on a confirmation dialog, however the test is run.
	UE::FUnattendedScriptScope UnattendedScript;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflightScript"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	const FString SourcePackage = TEXT("/Game/MetaHumanPreflightScript/Source/SK_Script");
	TArray<uint8> AssetBytes;
	if (!TestTrue(TEXT("Save harmless native fixture"), SaveMeshFixture(SourcePackage, TEXT("root"), Directory, AssetBytes)))
	{
		return false;
	}
	// A Python startup script copied to Content/Python runs the next time the editor starts.
	const TArray<uint8> ScriptBytes = ToBytes(TEXT("import unreal\n"));
	for (const bool bListed : {true, false})
	{
		const FString ArchiveFilename = Directory / (bListed ? TEXT("Listed.mhpkg") : TEXT("Unlisted.mhpkg"));
		WriteSingleItemArchive(ArchiveFilename, {SourcePackage}, {
			{TEXT("SK_Script.uasset"), AssetBytes},
			{TEXT("Python/init_unreal.py"), ScriptBytes, bListed}
		});
		AddExpectedError(bListed ? TEXT("unsupported listed file") : TEXT("unlisted files"), EAutomationExpectedErrorFlags::Contains, 0);
		TStrongObjectPtr<UMetaHumanAssetReport> Report(NewObject<UMetaHumanAssetReport>());
		TestFalse(bListed ? TEXT("Listed Python script rejects the archive") : TEXT("Unlisted Python script rejects the archive"),
			FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TEXT("/Game/MetaHumanPreflightScript/Target"), true, Report.Get()).IsValid());
		TestTrue(TEXT("Rejection is reported as a failure"), Report->GetReportResult() == EMetaHumanOperationResult::Failure);

		// The scripting entry point runs the same preflight and refuses before queueing anything, even when the caller
		// accepts capability warnings.
		FMetaHumanImportOptions Options;
		Options.bAcceptCapabilityWarnings = true;
		TStrongObjectPtr<UMetaHumanAssetReport> ImportReport(NewObject<UMetaHumanAssetReport>());
		TFuture<bool> Imported = UMetaHumanAssetManager::ImportArchive(ArchiveFilename, Options, ImportReport.Get());
		TestTrue(TEXT("ImportArchive completes immediately"), Imported.IsReady());
		TestFalse(TEXT("ImportArchive refuses the archive"), Imported.IsReady() && Imported.Get());
		TestTrue(TEXT("ImportArchive refuses it for the script"),
			ImportReport->GenerateRawReport().Contains(bListed ? TEXT("unsupported listed file") : TEXT("unlisted files")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportManifestRoundTripTest, "MetaHuman.ProjectUtilities.UnitTests.ImportManifestRoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportManifestRoundTripTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanManifestRoundTrip"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	// UMetaHumanAssetManager::CreateArchive serializes the whole description, embeds the verification report, and
	// records the export quality once per Blueprint, so values can repeat.
	TStrongObjectPtr<UMetaHumanAssetReport> VerificationReport(NewObject<UMetaHumanAssetReport>());
	VerificationReport->AddWarning({FText::FromString(TEXT("Verification note"))});
	FMetaHumanAssetDescription Description;
	Description.Name = TEXT("OA_RoundTrip");
	Description.AssetType = EMetaHumanAssetType::OutfitClothing;
	Description.DependentPackages = {TEXT("/Game/RoundTrip/OA_RoundTrip"), TEXT("/Game/RoundTrip/Textures/T_RoundTrip")};
	Description.TotalSize = 1234;
	Description.Details.PlatformsIncluded.Init(EMetaHumanQualityLevel::High, 5);
	Description.Details.NumVirtualTextures = 2;
	Description.VerificationReport = VerificationReport.Get();
	Description.PackageRedirects.Add(TEXT("OA_RoundTrip/Shared/M_Shared"), TEXT("/Game/Shared/M_Shared"));
	FJsonObjectConverter::CustomExportCallback EmbedVerificationReport = FJsonObjectConverter::CustomExportCallback::CreateLambda(
		[](FProperty* Property, const void* Value) -> TSharedPtr<FJsonValue>
		{
			const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(Property);
			const UMetaHumanAssetReport* Report = ObjectProperty && ObjectProperty->GetName() == TEXT("VerificationReport")
				? Cast<UMetaHumanAssetReport>(ObjectProperty->GetObjectPropertyValue(Value))
				: nullptr;
			if (!Report)
			{
				return nullptr;
			}
			TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
			FJsonObjectConverter::UStructToJsonObject(UMetaHumanAssetReport::StaticClass(), Report, Out);
			return MakeShared<FJsonValueObject>(Out);
		});
	FString Json;
	if (!TestTrue(TEXT("Serialize manifest"), FJsonObjectConverter::UStructToJsonObjectString(Description, Json, 0, 0, 0, &EmbedVerificationReport)))
	{
		return false;
	}
	const FString ArchiveFilename = Directory / TEXT("Manifest.mhpkg");
	{
		FZipArchiveWriter Writer(FPlatformFileManager::Get().GetPlatformFile().OpenWrite(*ArchiveFilename));
		AddTextFile(Writer, TEXT("Manifest.json"), Json);
	}
	const TSharedPtr<FZipArchiveReader> Archive = ImportPolicy::OpenArchive(ArchiveFilename);
	const TSharedPtr<FJsonObject> Manifest = Archive ? ImportPolicy::ReadJson(*Archive, TEXT("Manifest.json")) : nullptr;
	FImportManifest Parsed;
	if (!TestNotNull(TEXT("Exported manifest passes strict JSON reading"), Manifest.Get())
		|| !TestTrue(TEXT("Exported manifest parses"), ImportPolicy::ParseManifest(*Manifest, Parsed)))
	{
		AddInfo(Json);
		return false;
	}
	TestEqual(TEXT("Name"), Parsed.Name, Description.Name);
	TestTrue(TEXT("Asset type"), Parsed.AssetType == Description.AssetType);
	TestEqual(TEXT("Dependent packages"), Parsed.DependentPackages, Description.DependentPackages);
	TestEqual(TEXT("Repeated qualities"), Parsed.Details.PlatformsIncluded.Num(), 5);
	TestEqual(TEXT("Virtual textures"), Parsed.Details.NumVirtualTextures, 2);
	TestEqual(TEXT("Redirects"), Parsed.PackageRedirects.Num(), 1);

	// A path this long passes the per-folder limits, but would be fatal as an FName.
	const FString LongPackage = TEXT("/Game/") + FString::Join(TArray<FString>{FString::ChrN(252, TEXT('A')), FString::ChrN(252, TEXT('B')),
		FString::ChrN(252, TEXT('C')), FString::ChrN(252, TEXT('D'))}, TEXT("/")) + TEXT("/SK_Long");
	Manifest->SetArrayField(TEXT("dependentPackages"), TArray<TSharedPtr<FJsonValue>>{MakeShared<FJsonValueString>(LongPackage)});
	FImportManifest LongParsed;
	TestFalse(TEXT("Package path too long for an FName is rejected"), ImportPolicy::ParseManifest(*Manifest, LongParsed));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightContentRootsTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPreflightContentRoots",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightContentRootsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	UE::FUnattendedScriptScope UnattendedScript;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflightRoots"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	const FString SourcePackage = TEXT("/Game/MetaHumanPreflightRoots/Source/SK_Roots");
	TArray<uint8> AssetBytes;
	if (!TestTrue(TEXT("Save harmless native fixture"), SaveMeshFixture(SourcePackage, TEXT("root"), Directory, AssetBytes)))
	{
		return false;
	}
	const FString ArchiveFilename = Directory / TEXT("Roots.mhpkg");
	WriteSingleItemArchive(ArchiveFilename, {SourcePackage}, {{TEXT("SK_Roots.uasset"), AssetBytes}});

	// Content plugins and UEFN projects mount their own content roots, and assets can be dropped into either.
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("MetaHumanSDK"));
	if (!TestTrue(TEXT("MetaHumanSDK content is mounted"), Plugin.IsValid() && Plugin->CanContainContent()))
	{
		return false;
	}
	const FString PluginTargetRoot = Plugin->GetMountedAssetPath() / TEXT("MetaHumanPreflightRoots/Target");
	TestTrue(TEXT("Plugin content destination accepted"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), PluginTargetRoot, false, nullptr).IsValid());

	AddExpectedError(TEXT("MetaHuman archive preflight:"), EAutomationExpectedErrorFlags::Contains, 0);
	TestFalse(TEXT("Script package destination rejected"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TEXT("/Script/MetaHumanPreflightRoots"), false, nullptr).IsValid());

	// Source packages become package redirects during the import, so an archive must not name engine content.
	const FString EngineSourceArchiveFilename = Directory / TEXT("EngineSource.mhpkg");
	WriteSingleItemArchive(EngineSourceArchiveFilename, {TEXT("/Engine/MetaHumanPreflightRoots/SK_Roots")}, {{TEXT("SK_Roots.uasset"), AssetBytes}});
	TestFalse(TEXT("Engine source package rejected"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(EngineSourceArchiveFilename), PluginTargetRoot, false, nullptr).IsValid());

	// The importer loads the root asset from its own file, so no other file may be redirected to the root package.
	const FString RootRedirectArchiveFilename = Directory / TEXT("RootRedirect.mhpkg");
	{
		FZipArchiveWriter Writer(FPlatformFileManager::Get().GetPlatformFile().OpenWrite(*RootRedirectArchiveFilename));
		AddTextFile(Writer, TEXT("Manifest.json"), FString::Printf(
			TEXT("{\"name\":\"SK_Roots\",\"assetType\":\"SkeletalClothing\",\"dependentPackages\":[\"%s\"],\"packageRedirects\":{\"Other\":\"%s\"}}"),
			*SourcePackage,
			*SourcePackage));
		AddTextFile(Writer, TEXT("FileList.json"), TEXT("{\"files\":[{\"path\":\"Other.uasset\",\"version\":\"0.0\"}]}"));
		Writer.AddFile(TEXT("Other.uasset"), AssetBytes, FDateTime::Now());
	}
	AddExpectedError(TEXT("Diagnostic: Redirect names the root package"), EAutomationExpectedErrorFlags::Contains, 0);
	TStrongObjectPtr<UMetaHumanAssetReport> RootRedirectReport(NewObject<UMetaHumanAssetReport>());
	TestFalse(TEXT("Redirect claiming the root package rejected"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(RootRedirectArchiveFilename), PluginTargetRoot, true, RootRedirectReport.Get()).IsValid());
	TestTrue(TEXT("Root redirect is the reason"), RootRedirectReport->GenerateRawReport().Contains(TEXT("Redirect names the root package")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightSharedDependencyTest,"MetaHuman.ProjectUtilities.UnitTests.ImportPreflightSharedDependency",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightSharedDependencyTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	// Declined warnings must fail the import rather than wait on a confirmation dialog, however the test is run.
	UE::FUnattendedScriptScope UnattendedScript;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflightShared"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};

	// Builds a two-item archive whose items both depend on SkeletonPackageName. When bExternal is set the skeleton lives
	// outside the source folder and the exporter bundles it under each item root with a redirect; otherwise it is a sibling
	// package that both items list at the same relative path. With bDivergentCopies the second item's copy has different
	// bytes, which must be rejected because both copies would be written to one destination.
	auto ValidateSharedDependency = [this, &Directory](
		const FString& Label,
		const FString& SkeletonPackageName,
		const FString& ItemPrefix,
		bool bExternal,
		bool bDivergentCopies) -> bool
	{
		const FString SourceRoot = TEXT("/Game/MetaHumanPreflightShared/Source");
		const FString SkeletonName = FPackageName::GetShortName(SkeletonPackageName);
		UPackage* SkeletonPackage = CreatePackage(*SkeletonPackageName);
		USkeleton* Skeleton = NewObject<USkeleton>(SkeletonPackage, *SkeletonName, RF_Public | RF_Standalone);
		{
			FReferenceSkeletonModifier SkeletonBones(Skeleton);
			SkeletonBones.Add(FMeshBoneInfo(TEXT("root"), TEXT("root"), INDEX_NONE), FTransform::Identity);
		}
		const FString ItemNames[] = {ItemPrefix + TEXT("A"), ItemPrefix + TEXT("B")};
		UPackage* MeshPackages[UE_ARRAY_COUNT(ItemNames)] = {};
		USkeletalMesh* Meshes[UE_ARRAY_COUNT(ItemNames)] = {};
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(ItemNames); ++Index)
		{
			MeshPackages[Index] = CreatePackage(*(SourceRoot / ItemNames[Index]));
			Meshes[Index] = NewObject<USkeletalMesh>(MeshPackages[Index], *ItemNames[Index], RF_Public | RF_Standalone);
			{
				FReferenceSkeletonModifier MeshSkeleton(Meshes[Index]->GetRefSkeleton(), Skeleton);
				MeshSkeleton.Add(FMeshBoneInfo(TEXT("root"), TEXT("root"), INDEX_NONE), FTransform::Identity);
			}
			Meshes[Index]->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
		}
		ON_SCOPE_EXIT
		{
			for (int32 Index = 0; Index < UE_ARRAY_COUNT(ItemNames); ++Index)
			{
				Meshes[Index]->ClearFlags(RF_Standalone);
				MeshPackages[Index]->MarkAsGarbage();
			}
			Skeleton->ClearFlags(RF_Standalone);
			SkeletonPackage->MarkAsGarbage();
		};

		TArray<uint8> SkeletonBytes[UE_ARRAY_COUNT(ItemNames)];
		TArray<uint8> MeshBytes[UE_ARRAY_COUNT(ItemNames)];
		if (!TestTrue(TEXT("Save skeleton fixture"), SavePackageBytes(SkeletonPackage, Skeleton, Directory, SkeletonBytes[0])))
		{
			return false;
		}
		SkeletonBytes[1] = SkeletonBytes[0];
		if (bDivergentCopies)
		{
			{
				FReferenceSkeletonModifier SkeletonBones(Skeleton);
				SkeletonBones.Add(FMeshBoneInfo(TEXT("extra"), TEXT("extra"), 0), FTransform::Identity);
			}
			if (!TestTrue(TEXT("Save divergent skeleton fixture"), SavePackageBytes(SkeletonPackage, Skeleton, Directory, SkeletonBytes[1]))
				|| !TestTrue(TEXT("Divergent copies differ"), SkeletonBytes[0] != SkeletonBytes[1]))
			{
				return false;
			}
		}
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(ItemNames); ++Index)
		{
			if (!TestTrue(TEXT("Save mesh fixture"), SavePackageBytes(MeshPackages[Index], Meshes[Index], Directory, MeshBytes[Index])))
			{
				return false;
			}
		}

		const FString ArchiveFilename = Directory / ItemPrefix + TEXT(".mhpkg");
		{
			FZipArchiveWriter Writer(FPlatformFileManager::Get().GetPlatformFile().OpenWrite(*ArchiveFilename));
			auto SkeletonPath = [&SkeletonPackageName, &SkeletonName, bExternal](const FString& ItemName)
			{
				FString ExternalPath = SkeletonPackageName;
				ExternalPath.RemoveFromStart(TEXT("/Game/"));
				return bExternal ? ItemName / ExternalPath : SkeletonName;
			};
			auto MakeManifest = [&SourceRoot, &SkeletonPackageName, &SkeletonPath, bExternal](const FString& ItemName)
			{
				const FString Redirects = bExternal
					? FString::Printf(TEXT(",\"packageRedirects\":{\"%s\":\"%s\"}"), *SkeletonPath(ItemName), *SkeletonPackageName)
					: FString();
				return FString::Printf(TEXT("{\"name\":\"%s\",\"assetType\":\"SkeletalClothing\",\"dependentPackages\":[\"%s\",\"%s\"]%s}"),
					*ItemName, *(SourceRoot / ItemName), *SkeletonPackageName, *Redirects);
			};
			AddTextFile(Writer, TEXT("Manifest.json"), MakeManifest(ItemNames[0]));
			AddTextFile(Writer, TEXT("ArchiveContents.json"), FString::Printf(TEXT("{\"containedArchives\":[\"%s\",\"%s\"]}"), *ItemNames[0], *ItemNames[1]));
			for (int32 Index = 0; Index < UE_ARRAY_COUNT(ItemNames); ++Index)
			{
				const FString& ItemName = ItemNames[Index];
				const FString SharedPath = SkeletonPath(ItemName) + TEXT(".uasset");
				AddTextFile(Writer, ItemName / TEXT("Manifest.json"), MakeManifest(ItemName));
				AddTextFile(Writer, ItemName / TEXT("FileList.json"), FString::Printf(
					TEXT("{\"files\":[{\"path\":\"%s.uasset\",\"version\":\"0.0\"},{\"path\":\"%s\",\"version\":\"0.0\"}]}"),
					*ItemName,
					*SharedPath));
				Writer.AddFile(ItemName / (ItemName + TEXT(".uasset")), MeshBytes[Index], FDateTime::Now());
				Writer.AddFile(ItemName / SharedPath, SkeletonBytes[Index], FDateTime::Now());
			}
		}

		TStrongObjectPtr<UMetaHumanAssetReport> Report(NewObject<UMetaHumanAssetReport>());
		if (bDivergentCopies)
		{
			AddExpectedError(TEXT("ambiguous destination"), EAutomationExpectedErrorFlags::Contains, 0);
		}
		const TSharedPtr<const FValidatedImportPlan> Plan = FValidatedImportPlan::Create(
			ImportPolicy::OpenArchive(ArchiveFilename),
			TEXT("/Game/MetaHumanPreflightShared/Target"),
			false,
			Report.Get());
		if (bDivergentCopies)
		{
			return TestFalse(*FString::Printf(TEXT("%s: divergent copies of one destination are rejected"), *Label), Plan.IsValid());
		}
		if (!TestTrue(*FString::Printf(TEXT("%s: items sharing a dependency are accepted"), *Label), Plan.IsValid()))
		{
			AddInfo(Report->GenerateRawReport());
			return false;
		}
		return TestEqual(*FString::Printf(TEXT("%s: both items validated"), *Label), Plan->GetItems().Num(), 2);
	};

	ValidateSharedDependency(TEXT("External"), TEXT("/Game/MetaHumanPreflightShared/Shared/SKEL_Shared"), TEXT("SK_External"), true, false);
	ValidateSharedDependency(TEXT("Sibling"), TEXT("/Game/MetaHumanPreflightShared/Source/SKEL_Sibling"), TEXT("SK_Sibling"), false, false);
	ValidateSharedDependency(TEXT("Divergent"), TEXT("/Game/MetaHumanPreflightShared/Source/SKEL_Divergent"), TEXT("SK_Divergent"), false, true);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightCapabilityTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPreflightCapability",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightCapabilityTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	// Declined warnings must fail the import rather than wait on a confirmation dialog, however the test is run.
	UE::FUnattendedScriptScope UnattendedScript;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflightCapability"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	// The package looks like it references a Python script node without containing any code.
	const FString SourcePackage = TEXT("/Game/MetaHumanPreflightCapability/Source/SK_Capability");
	TArray<uint8> AssetBytes;
	if (!TestTrue(TEXT("Save capability fixture"), SaveMeshFixture(SourcePackage, TEXT("K2Node_ExecutePythonScript"), Directory, AssetBytes)))
	{
		return false;
	}
	const FString ArchiveFilename = Directory / TEXT("Capability.mhpkg");
	WriteSingleItemArchive(ArchiveFilename, {SourcePackage}, {{TEXT("SK_Capability.uasset"), AssetBytes}});

	AddExpectedError(TEXT("capability warnings require explicit acceptance"), EAutomationExpectedErrorFlags::Contains, 0);
	TStrongObjectPtr<UMetaHumanAssetReport> DeclinedReport(NewObject<UMetaHumanAssetReport>());
	TestFalse(TEXT("Detected capability is not imported without acceptance"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TEXT("/Game/MetaHumanPreflightCapability/Target"), false, DeclinedReport.Get()).IsValid());
	TestTrue(TEXT("Detected capability is reported"), DeclinedReport->GenerateRawReport().Contains(TEXT("Python script node")));

	TStrongObjectPtr<UMetaHumanAssetReport> AcceptedReport(NewObject<UMetaHumanAssetReport>());
	TestTrue(TEXT("Accepted capability imports"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TEXT("/Game/MetaHumanPreflightCapability/Target"), true, AcceptedReport.Get()).IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightStartupUtilityTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPreflightStartupUtility",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightStartupUtilityTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	// Declined warnings must fail the import rather than wait on a confirmation dialog, however the test is run.
	UE::FUnattendedScriptScope UnattendedScript;
	UClass* BlueprintClass = FindObject<UClass>(nullptr, TEXT("/Script/Blutility.EditorUtilityBlueprint"));
	UClass* ParentClass = FindObject<UClass>(nullptr, TEXT("/Script/Blutility.EditorUtilityObject"));
	if (!TestNotNull(TEXT("Editor utility blueprint class"), BlueprintClass) || !TestNotNull(TEXT("Editor utility object class"), ParentClass))
	{
		return false;
	}
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflightStartup"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	// Packages marked as garbage stay findable until garbage collection, so a rerun must not reuse their names.
	const FString Suffix = FGuid::NewGuid().ToString();
	const FString RootName = TEXT("SK_Startup") + Suffix;
	const FString UtilityName = TEXT("EUB_Startup") + Suffix;
	const FString RootPackage = TEXT("/Game/MetaHumanPreflightStartup/Source/") + RootName;
	const FString UtilityPackageName = TEXT("/Game/MetaHumanPreflightStartup/Source/") + UtilityName;
	TArray<uint8> RootBytes;
	if (!TestTrue(TEXT("Save root fixture"), SaveMeshFixture(RootPackage, TEXT("root"), Directory, RootBytes)))
	{
		return false;
	}

	// An editor utility that runs when the editor starts, or as soon as the asset registry discovers it. It is never
	// compiled with any graph, so saving it runs nothing.
	UPackage* UtilityPackage = CreatePackage(*UtilityPackageName);
	UBlueprint* Utility = FKismetEditorUtilities::CreateBlueprint(
		ParentClass,
		UtilityPackage,
		*UtilityName,
		BPTYPE_Normal,
		BlueprintClass,
		UBlueprintGeneratedClass::StaticClass());
	ON_SCOPE_EXIT
	{
		if (Utility)
		{
			Utility->ClearFlags(RF_Standalone);
			if (Utility->GeneratedClass)
			{
				Utility->GeneratedClass->ClearFlags(RF_Standalone);
			}
		}
		UtilityPackage->MarkAsGarbage();
	};
	if (!TestNotNull(TEXT("Editor utility blueprint"), Utility) || !TestNotNull(TEXT("Generated class"), Utility->GeneratedClass.Get()))
	{
		return false;
	}
	FBoolProperty* RunOnStartup = FindFProperty<FBoolProperty>(Utility->GeneratedClass, TEXT("bRunEditorUtilityOnStartup"));
	if (!TestNotNull(TEXT("Run-on-startup property"), RunOnStartup))
	{
		return false;
	}
	RunOnStartup->SetPropertyValue_InContainer(Utility->GeneratedClass->GetDefaultObject(), true);
	TArray<uint8> UtilityBytes;
	if (!TestTrue(TEXT("Save editor utility fixture"), SavePackageBytes(UtilityPackage, Utility, Directory, UtilityBytes)))
	{
		return false;
	}

	const FString ArchiveFilename = Directory / TEXT("Startup.mhpkg");
	WriteSingleItemArchive(ArchiveFilename, {RootPackage, UtilityPackageName}, {
		{RootName + TEXT(".uasset"), RootBytes},
		{UtilityName + TEXT(".uasset"), UtilityBytes}
	});

	AddExpectedError(TEXT("capability warnings require explicit acceptance"), EAutomationExpectedErrorFlags::Contains, 0);
	TStrongObjectPtr<UMetaHumanAssetReport> DeclinedReport(NewObject<UMetaHumanAssetReport>());
	TestFalse(TEXT("Startup utility is not imported without acceptance"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TEXT("/Game/MetaHumanPreflightStartup/Target"), false, DeclinedReport.Get()).IsValid());
	const FString Warnings = DeclinedReport->GenerateRawReport();
	TestTrue(TEXT("Startup execution is reported"), Warnings.Contains(TEXT("runs editor code at startup")));
	TestTrue(TEXT("Editor utility is reported"), Warnings.Contains(TEXT("is an editor utility")));
	// The utility's class, default object, functions and graph are all references to it; each finding is listed once.
	auto CountOf = [&Warnings](const TCHAR* Finding)
	{
		int32 Count = 0;
		for (int32 Start = Warnings.Find(Finding); Start != INDEX_NONE; Start = Warnings.Find(Finding, ESearchCase::IgnoreCase, ESearchDir::FromStart, Start + 1))
		{
			++Count;
		}
		return Count;
	};
	TestEqual(TEXT("Editor utility code is one warning"), CountOf(TEXT("uses editor utility code")), 1);
	TestEqual(TEXT("Editor utility ancestry is one warning"), CountOf(TEXT("derives from an editor utility class")), 1);
	if (!Warnings.Contains(TEXT("runs editor code at startup")))
	{
		AddInfo(Warnings);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightRigDataTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPreflightRigData",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightRigDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	// MetaHumans ship a Control Rig shape library for their gizmos, and animation sequences embed the native FK rig they
	// are evaluated through. Neither carries authored rig logic, so neither may be mistaken for a rig.
	UClass* ShapeLibraryClass = FindObject<UClass>(nullptr, TEXT("/Script/ControlRig.ControlRigShapeLibrary"));
	UClass* FKRigClass = FindObject<UClass>(nullptr, TEXT("/Script/ControlRig.FKControlRig"));
	if (!ShapeLibraryClass || !FKRigClass)
	{
		AddInfo(TEXT("Skipped: the Control Rig module is not loaded."));
		return true;
	}
	// A declined warning must fail the import rather than wait on a confirmation dialog, however the test is run.
	UE::FUnattendedScriptScope UnattendedScript;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflightShapes"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	// Packages marked as garbage stay findable until garbage collection, so a rerun must not reuse their names.
	const FString Suffix = FGuid::NewGuid().ToString();
	const FString RootName = TEXT("SK_Shapes") + Suffix;
	const FString LibraryName = TEXT("CRSL_Shapes") + Suffix;
	const FString RootPackage = TEXT("/Game/MetaHumanPreflightShapes/Source/") + RootName;
	const FString LibraryPackageName = TEXT("/Game/MetaHumanPreflightShapes/Source/") + LibraryName;
	const FString RigName = TEXT("FK_Shapes") + Suffix;
	const FString RigPackageName = TEXT("/Game/MetaHumanPreflightShapes/Source/") + RigName;
	TArray<uint8> RootBytes;
	if (!TestTrue(TEXT("Save root fixture"), SaveMeshFixture(RootPackage, TEXT("root"), Directory, RootBytes)))
	{
		return false;
	}
	UPackage* LibraryPackage = CreatePackage(*LibraryPackageName);
	UObject* Library = NewObject<UObject>(LibraryPackage, ShapeLibraryClass, *LibraryName, RF_Public | RF_Standalone);
	ON_SCOPE_EXIT
	{
		Library->ClearFlags(RF_Standalone);
		LibraryPackage->MarkAsGarbage();
	};
	TArray<uint8> LibraryBytes;
	if (!TestTrue(TEXT("Save shape library fixture"), SavePackageBytes(LibraryPackage, Library, Directory, LibraryBytes)))
	{
		return false;
	}
	UPackage* RigPackage = CreatePackage(*RigPackageName);
	UObject* Rig = NewObject<UObject>(RigPackage, FKRigClass, *RigName, RF_Public | RF_Standalone);
	ON_SCOPE_EXIT
	{
		Rig->ClearFlags(RF_Standalone);
		RigPackage->MarkAsGarbage();
	};
	TArray<uint8> RigBytes;
	if (!TestTrue(TEXT("Save FK rig fixture"), SavePackageBytes(RigPackage, Rig, Directory, RigBytes)))
	{
		return false;
	}

	const FString ArchiveFilename = Directory / TEXT("Shapes.mhpkg");
	WriteSingleItemArchive(ArchiveFilename, {RootPackage, LibraryPackageName, RigPackageName}, {
		{RootName + TEXT(".uasset"), RootBytes},
		{LibraryName + TEXT(".uasset"), LibraryBytes},
		{RigName + TEXT(".uasset"), RigBytes}
	});
	TStrongObjectPtr<UMetaHumanAssetReport> Report(NewObject<UMetaHumanAssetReport>());
	TestTrue(TEXT("Rig data imports without accepting warnings"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TEXT("/Game/MetaHumanPreflightShapes/Target"), false, Report.Get()).IsValid());
	TestFalse(TEXT("Rig data raises no warning"), Report->HasWarnings());
	if (Report->HasWarnings())
	{
		AddInfo(Report->GenerateRawReport());
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightTableCountTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPreflightTableCount",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightTableCountTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	// Declined warnings must fail the import rather than wait on a confirmation dialog, however the test is run.
	UE::FUnattendedScriptScope UnattendedScript;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflightTables"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	const FString SourcePackage = TEXT("/Game/MetaHumanPreflightTables/Source/SK_Tables");
	TArray<uint8> AssetBytes;
	if (!TestTrue(TEXT("Save harmless native fixture"), SaveMeshFixture(SourcePackage, TEXT("root"), Directory, AssetBytes)))
	{
		return false;
	}

	// Rewrite the summary in place with a table count the package could never hold. Reading the table would reserve
	// memory for every declared entry; the soft object path count also overflows the package reader's size check.
	auto ExpectRejectedCount = [this, &Directory, &SourcePackage, &AssetBytes](
		const TCHAR* Table,
		TFunctionRef<void(FPackageFileSummary&)> SetCount)
	{
		TArray<uint8> PackageBytes = AssetBytes;
		FPackageFileSummary Summary;
		FMemoryReader SummaryReader(PackageBytes);
		SummaryReader << Summary;
		const int64 SummarySize = SummaryReader.Tell();
		SetCount(Summary);
		TArray<uint8> SummaryBytes;
		FMemoryWriter SummaryWriter(SummaryBytes);
		SummaryWriter << Summary;
		if (!TestEqual(FString::Printf(TEXT("%s: rewritten summary keeps its size"), Table), static_cast<int64>(SummaryBytes.Num()), SummarySize))
		{
			return;
		}
		FMemory::Memcpy(PackageBytes.GetData(), SummaryBytes.GetData(), SummaryBytes.Num());

		const FString ArchiveFilename = Directory / Table + TEXT(".mhpkg");
		WriteSingleItemArchive(ArchiveFilename, {SourcePackage}, {{TEXT("SK_Tables.uasset"), PackageBytes}});
		TStrongObjectPtr<UMetaHumanAssetReport> Report(NewObject<UMetaHumanAssetReport>());
		TestFalse(FString::Printf(TEXT("%s: impossible count is not imported without acceptance"), Table),
			FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), TEXT("/Game/MetaHumanPreflightTables/Target"), false, Report.Get()).IsValid());
		TestTrue(FString::Printf(TEXT("%s: impossible count is reported"), Table), Report->GenerateRawReport().Contains(TEXT("table counts exceed")));
	};
	AddExpectedError(TEXT("capability warnings require explicit acceptance"), EAutomationExpectedErrorFlags::Contains, 0);
	ExpectRejectedCount(TEXT("Exports"), [](FPackageFileSummary& Summary)
	{
		Summary.ExportCount = MAX_int32 / 64;
	});
	ExpectRejectedCount(TEXT("SoftObjectPaths"), [](FPackageFileSummary& Summary)
	{
		Summary.SoftObjectPathsCount = 0x20000000;
	});
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportPreflightAssemblyVersionTest, "MetaHuman.ProjectUtilities.UnitTests.ImportPreflightAssemblyVersion",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportPreflightAssemblyVersionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	using namespace UE::MetaHuman::ImportTest;
	if (!FModuleManager::Get().IsModuleLoaded(TEXT("LiveLink")))
	{
		AddInfo(TEXT("Skipped: assembly imports need the LiveLink plugin."));
		return true;
	}
	UE::FUnattendedScriptScope UnattendedScript;
	const FString Directory = MakeTempDirectory(TEXT("MetaHumanPreflightVersion"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	// FMetaHumanVersion verifies that a version has three parts, so a two-part version must be rejected by the preflight
	// before anything constructs one from the archive.
	const FString ArchiveFilename = Directory / TEXT("Version.mhpkg");
	{
		FZipArchiveWriter Writer(FPlatformFileManager::Get().GetPlatformFile().OpenWrite(*ArchiveFilename));
		AddTextFile(Writer, TEXT("Manifest.json"),
			TEXT("{\"name\":\"Ada\",\"assetType\":\"CharacterAssembly\",\"dependentPackages\":[\"/Game/MetaHumanPreflightVersion/Ada/BP_Ada\"]}"));
		AddTextFile(Writer, TEXT("FileList.json"), TEXT("{\"files\":[{\"path\":\"Ada/VersionInfo.txt\",\"version\":\"0.0\"}]}"));
		AddTextFile(Writer, TEXT("Ada/VersionInfo.txt"), TEXT("{\"MetaHumanVersion\":\"1.2\"}"));
	}
	AddExpectedError(TEXT("Invalid version metadata"), EAutomationExpectedErrorFlags::Contains, 0);
	TStrongObjectPtr<UMetaHumanAssetReport> Report(NewObject<UMetaHumanAssetReport>());
	TestFalse(TEXT("Two-part assembly version rejected"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(ArchiveFilename), FMetaHumanImportDescription::DefaultDestinationPath, true, Report.Get()).IsValid());

	// FImportPaths would map a file outside any folder onto the character folder itself.
	const FString LooseArchiveFilename = Directory / TEXT("Loose.mhpkg");
	{
		FZipArchiveWriter Writer(FPlatformFileManager::Get().GetPlatformFile().OpenWrite(*LooseArchiveFilename));
		AddTextFile(Writer, TEXT("Manifest.json"),
			TEXT("{\"name\":\"Ada\",\"assetType\":\"CharacterAssembly\",\"dependentPackages\":[\"/Game/MetaHumanPreflightVersion/Ada/BP_Ada\"]}"));
		AddTextFile(Writer, TEXT("FileList.json"), TEXT("{\"files\":[{\"path\":\"Loose.uasset\",\"version\":\"0.0\"}]}"));
		AddTextFile(Writer, TEXT("Loose.uasset"), TEXT("placeholder"));
	}
	AddExpectedError(TEXT("Assembly files must be inside a folder"), EAutomationExpectedErrorFlags::Contains, 0);
	TStrongObjectPtr<UMetaHumanAssetReport> LooseReport(NewObject<UMetaHumanAssetReport>());
	TestFalse(TEXT("Assembly file outside any folder rejected"),
		FValidatedImportPlan::Create(ImportPolicy::OpenArchive(LooseArchiveFilename), FMetaHumanImportDescription::DefaultDestinationPath, true, LooseReport.Get()).IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMetaHumanImportLayoutTest, "MetaHuman.ProjectUtilities.UnitTests.ImportLayout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMetaHumanImportLayoutTest::RunTest(const FString& Parameters)
{
	using namespace UE::MetaHuman;
	// CreateArchive writes assembly dependencies relative to the folder holding the character and Common, so a
	// dependency beside the character, such as Hair/, goes to the character folder without its first folder.
	const FImportPaths Paths(TEXT("Ada"), TEXT("/Game/Source"), TEXT("/Game/MetaHumans/Common"), TEXT("/Game/MetaHumans/Ada"));
	const TMap<FString, FString> NoRedirects;
	const FAssetOperationPath Hair = ImportLayout::MakeOperationPath(Paths, NoRedirects, TEXT("Hair/PA_Ada_Hair.uasset"));
	TestEqual(TEXT("Sibling folder source"), Hair.SourcePackage, FString(TEXT("/Game/Source/Hair/PA_Ada_Hair")));
	TestEqual(TEXT("Sibling folder destination"), Hair.DestinationPackage, FString(TEXT("/Game/MetaHumans/Ada/PA_Ada_Hair")));
	const FAssetOperationPath Common = ImportLayout::MakeOperationPath(Paths, NoRedirects, TEXT("Common/Face/M_Face.uasset"));
	TestEqual(TEXT("Common destination"), Common.DestinationPackage, FString(TEXT("/Game/MetaHumans/Common/Face/M_Face")));
	const TMap<FString, FString> Redirects = {{TEXT("Ada/AdditionalAssets/Shared/T_Shared"), TEXT("/Game/Shared/T_Shared")}};
	const FAssetOperationPath External = ImportLayout::MakeOperationPath(Paths, Redirects, TEXT("Ada/AdditionalAssets/Shared/T_Shared.uasset"));
	TestEqual(TEXT("Redirected source"), External.SourcePackage, FString(TEXT("/Game/Shared/T_Shared")));
	TestEqual(TEXT("Redirected destination"), External.DestinationPackage, FString(TEXT("/Game/MetaHumans/Ada/AdditionalAssets/Shared/T_Shared")));
	return true;
}
