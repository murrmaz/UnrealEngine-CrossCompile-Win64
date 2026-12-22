// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "DNA.h"
#include "DNAAsset.h"
#include "DNA3Asset.h"
#include "DNA3AssetDetails.h"
#include "DNA3AssetFactory.h"
#include "DNA3AssetImportData.h"
#include "DNA3AssetUserData.h"
#include "DNA3ConversionTestFixture.h"
#include "DNA3CoordinateSystem.h"
#include "DNA3LegacyDNAConverter.h"
#include "DNA3EditorTestSupport.h"
#include "DNA3Image.h"
#include "DNA3ImportDialogModel.h"
#include "DNA3ImportOptions.h"
#include "DNA3ObjectCensus.h"
#include "DNA3ProjectConversion.h"
#include "DNA3VendoredRevisions.h"
#include "DNAAssetUserData.h"
#include "DNACommon.h"
#include "RL5AnimBlueprintBuilder.h"
#include "RL5AnimNodeFixture.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "AnimGraphNode_Base.h"
#include "Animation/AnimBlueprint.h"
#include "Animation/Skeleton.h"
#include "AssetImportTask.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Containers/ArrayView.h"
#include "EditorFramework/AssetImportData.h"
#include "EditorReimportHandler.h"
#include "Engine/SkeletalMesh.h"
#include "Factories/Factory.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "InterchangeManager.h"
#include "InterchangeSourceData.h"
#include "InterchangeTranslatorBase.h"
#include "Interfaces/IPluginManager.h"
#include "Logging/LogVerbosity.h"
#include "Misc/AutomationTest.h"
#include "Misc/FeedbackContext.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "ModuleDescriptor.h"
#include "Modules/ModuleManager.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "Templates/Casts.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"

#include <arrayview/ArrayView.h>
#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/types/Objects.h>
#include <dna3/views/Descriptor.h>
#include <dna3algo/CoordinateSystem.h>
#include <dna3algo/Validation.h>
#include <dna3tools/Report.h>
#include <pma/ScopedPtr.h>
#include <tdm/CoordSys.h>
#include <tdm/Types.h>
#include <trio/streams/MemoryStream.h>

namespace UE::DNA3Editor::Tests
{
	using namespace UE::DNA3Editor::TestSupport;

	// The first DNA3 image of the suite, whichever rig it is; empty on a machine without the suite, which reports
	// the test as skipped (a warning), never as passed silently.
	static FString FirstSuiteImage(FAutomationTestBase& Test)
	{
		if (!SuiteNamed(Test))
		{
			return FString();
		}
		const TArray<FString> Names = SuiteFileNames(TEXT("dna3"), TEXT("*.dna3"));
		if (Names.IsEmpty())
		{
			Test.AddWarning(FString::Printf(TEXT("skipped: %s holds no .dna3 image; DNA3_TEST_SUITE_DIR names the suite directory"), *SuitePath(TEXT("dna3"))));
			return FString();
		}
		return SuitePath(*FPaths::Combine(TEXT("dna3"), Names[0]));
	}

	static UDNA3Asset* ImportThroughFactory(FAutomationTestBase& Test, const FString& Path, const TCHAR* Name)
	{
		UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
		UAssetImportTask* Task = NewObject<UAssetImportTask>(GetTransientPackage());
		Task->bAutomated = true;
		Task->Filename = Path;
		Factory->AssetImportTask = Task;

		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/RigLogic5Tests/%s"), Name));
		Package->SetFlags(RF_Transient);
		bool bCancelled = false;
		UObject* Object = Factory->ImportObject(UDNA3Asset::StaticClass(), Package, FName(Name), RF_Public | RF_Standalone | RF_Transient, Path, nullptr, bCancelled);
		UDNA3Asset* Asset = Cast<UDNA3Asset>(Object);
		if (Asset == nullptr)
		{
			Test.AddError(FString::Printf(TEXT("%s did not import"), *Path));
		}
		return Asset;
	}

	// A legacy file's bytes through the converter into a new asset, under Options or the defaults.
	static UDNA3Asset* ConvertFile(FAutomationTestBase& Test, const FString& Path, const TCHAR* Name, const UDNA3ImportOptions* Options = nullptr)
	{
		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/RigLogic5Tests/%s"), Name));
		Package->SetFlags(RF_Transient);
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(Package, FName(Name), RF_Public | RF_Standalone | RF_Transient);
		const UDNA3ImportOptions& Used = Options != nullptr ? *Options : *GetDefault<UDNA3ImportOptions>();
		TArray<uint8> Legacy;
		if (!FFileHelper::LoadFileToArray(Legacy, *Path) || !UDNA3AssetFactory::ImportSource(FDNA3LegacyDNAConverter().ConvertSource(Path, Legacy), Used, Asset))
		{
			Test.AddError(FString::Printf(TEXT("%s did not convert"), *Path));
			Release(Asset);
			return nullptr;
		}
		return Asset;
	}

	// Every byte the asset serializes: its properties, the image and the import data it instances.
	// The writer is persistent, or the bulk data writes nothing; object references travel as path names, so the
	// import data is serialized beside the reference that only names it.
	static TArray<uint8> SerializedState(UDNA3Asset& Asset)
	{
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes, true);
		FObjectAndNameAsStringProxyArchive Objects(Writer, /*bInLoadIfFindFails*/ false);
		Asset.Serialize(Objects);
		if (UObject* ImportData = Asset.AssetImportData)
		{
			ImportData->Serialize(Objects);
		}
		return Bytes;
	}

	// Two coordinate systems in the library's terms, spelled here apart from the factory: the default options'
	// and another a user may select.
	struct FSystem
	{
		tdm::coord_sys Axes;
		tdm::rot_sign Signs;
	};
	static const FSystem DefaultSystem = {{tdm::axis_dir::left, tdm::axis_dir::front, tdm::axis_dir::up}, {tdm::rot_dir::negative, tdm::rot_dir::negative, tdm::rot_dir::positive}};
	static const FSystem OtherSystem = {{tdm::axis_dir::left, tdm::axis_dir::down, tdm::axis_dir::front}, {tdm::rot_dir::positive, tdm::rot_dir::positive, tdm::rot_dir::positive}};

	// OtherSystem as the options name it.
	static FDNA3CoordinateSystem OtherSystemOption()
	{
		FDNA3CoordinateSystem System;
		System.XAxis = EDNA3AxisDirection::Left;
		System.YAxis = EDNA3AxisDirection::Down;
		System.ZAxis = EDNA3AxisDirection::Front;
		System.XRotation = EDNA3RotationDirection::Positive;
		System.YRotation = EDNA3RotationDirection::Positive;
		System.ZRotation = EDNA3RotationDirection::Positive;
		return System;
	}

	static bool Declares(const FDNA3LockedImage& LockedImage, const FSystem& System)
	{
		for (const dna3::Fragment* Fragment : LockedImage.GetDNA().fragments())
		{
			const dna3::Descriptor<dna3::ReadOnly> Descriptor = Fragment->descriptor();
			const tdm::coord_sys Axes = Descriptor.coordinateSystem();
			const tdm::rot_sign Signs = Descriptor.rotationSigns();
			if (Axes.x != System.Axes.x || Axes.y != System.Axes.y || Axes.z != System.Axes.z ||
				Signs.x != System.Signs.x || Signs.y != System.Signs.y || Signs.z != System.Signs.z ||
				Descriptor.faceWindingOrder() != dna3::FaceWinding::CW)
			{
				return false;
			}
		}
		return true;
	}

	// The image's bytes after the library itself converts it to System and saves it canonically: what an import
	// that converts must store. Empty, with an error, when a step refuses.
	static TArray<uint8> ConvertedByTheLibrary(FAutomationTestBase& Test, TConstArrayView<uint8> Bytes, const FSystem& System)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		pma::ScopedPtr<trio::MemoryStream> Source = pma::makeScoped<trio::MemoryStream>(MemRes);
		pma::ScopedPtr<dna3::DNA> DNA = pma::makeScoped<dna3::DNA>(MemRes);
		TArray<uint8> Converted;
		if (!Source->write(reinterpret_cast<const char*>(Bytes.GetData()), static_cast<std::size_t>(Bytes.Num())) || !Source->seek(0) || !DNA->load(Source.get()))
		{
			Test.AddError(TEXT("the library does not load the image for the conversion"));
			return Converted;
		}
		const dna3::DNA& Loaded = *DNA;
		const dna3::Descriptor<dna3::ReadOnly> Descriptor = Loaded.fragments()[0]->descriptor();
		const tdm::rot_seq Sequence = dna3algo::detectRotationSequence(Descriptor.coordinateSystem(), Descriptor.rotationSequence(), System.Axes);
		pma::ScopedPtr<trio::MemoryStream> Target = pma::makeScoped<trio::MemoryStream>(MemRes);
		if (!dna3algo::convertCoordinateSystem(DNA.get(), System.Axes, Sequence, System.Signs, dna3::FaceWinding::CW, MemRes) || !DNA->save(Target.get(), dna3::SavePolicy::Canonical))
		{
			Test.AddError(TEXT("the library does not convert or save the image"));
			return Converted;
		}
		Converted.Append(reinterpret_cast<const uint8*>(Target->mappedData()), static_cast<int32>(Target->mappedSize()));
		return Converted;
	}

	static const n2io::ObjectType CensusTypes[] = {
		dna3::objects::Joint,
		dna3::objects::RawControl,
		dna3::objects::GUIControl,
		dna3::objects::BlendShapeChannel,
		dna3::objects::AnimatedMap,
		dna3::objects::Mesh,
	};
}

// The factory's asset describes the image as the library reads the same bytes directly, and stores them as the
// library itself converts them to the default options' coordinate system.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetImportsASuiteDNA3Image,
	"RigLogic5.DNA3.Import.SuiteDNA3ImageDescribesWhatTheLibraryReads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetImportsASuiteDNA3Image::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor;
	using namespace UE::DNA3Editor::Tests;

	const FString Path = FirstSuiteImage(*this);
	if (Path.IsEmpty())
	{
		return true;
	}

	TArray<uint8> Bytes;
	if (!TestTrue(TEXT("the suite file reads"), FFileHelper::LoadFileToArray(Bytes, *Path)))
	{
		return false;
	}
	const TArray<uint8> Converted = ConvertedByTheLibrary(*this, Bytes, DefaultSystem);
	const TSharedPtr<FDNA3Image> Direct = FDNA3ImageTestSeam::Load(MoveTemp(Bytes)).Image;
	if (!TestTrue(TEXT("the library loads the suite file directly"), Direct.IsValid()))
	{
		return false;
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedDirect = Direct->TryLock();

	UDNA3Asset* Asset = ImportThroughFactory(*this, Path, TEXT("SuiteImage"));
	if (Asset == nullptr)
	{
		return false;
	}

	TestTrue(TEXT("import data source"), Asset->AssetImportData != nullptr && Asset->AssetImportData->ConvertedFrom.IsNull());
	TestEqual(TEXT("import data library revision"), Asset->AssetImportData != nullptr ? Asset->AssetImportData->DNA3Revision : FString(), FString(TEXT(DNA3LIB_DNA3_REVISION)));
	TestTrue(TEXT("import data converter revision is empty for a DNA3 source"), Asset->AssetImportData != nullptr && Asset->AssetImportData->DNA3ToolsRevision.IsEmpty());
	TestEqual(TEXT("fragment count"), FCString::Atoi(*UE::RL5Module::Tests::RegistryTag(*Asset, TEXT("NumFragments"))), static_cast<int32>(LockedDirect->GetDNA().fragments().size()));
	TestTrue(TEXT("import data coordinate system is the default options'"), Asset->AssetImportData != nullptr && Asset->AssetImportData->CoordinateSystem == FDNA3CoordinateSystem());
	const TSharedPtr<const FDNA3Image> Stored = Asset->GetImage();
	TestEqual(TEXT("image size"), Stored.IsValid() ? static_cast<int64>(Stored->GetBytes().Num()) : int64(-1), static_cast<int64>(Converted.Num()));
	if (TestTrue(TEXT("the asset's image loads"), Stored.IsValid()))
	{
		TestTrue(TEXT("the stored bytes are the source's as the library converts them"), Converted.Num() > 0 && SameBytes(Stored->GetBytes(), Converted));
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedStored = Stored->TryLock();
		TestTrue(TEXT("the stored image declares the default options' system"), Declares(LockedStored, DefaultSystem));

		const int32 StoredJoints = CountDefinedObjects(LockedStored->GetDNA(), dna3::objects::Joint);
		TestTrue(TEXT("the rig defines joints"), StoredJoints > 0);
		TestEqual(TEXT("joints through the asset and through the direct load"), StoredJoints, CountDefinedObjects(LockedDirect->GetDNA(), dna3::objects::Joint));

		const dna3::Fragment* First = LockedStored->GetDNA().fragments()[0];
		const dna3::Descriptor<dna3::ReadOnly> Descriptor = First->descriptor();
		TestEqual(TEXT("the database id tag is the image's"), UE::RL5Module::Tests::RegistryTag(*Asset, TEXT("DatabaseId")), FString::Printf(TEXT("%u"), static_cast<uint32>(First->databaseId())));
		TestEqual(TEXT("the asset id tag is the image's"), UE::RL5Module::Tests::RegistryTag(*Asset, TEXT("AssetId")), FString::Printf(TEXT("%u"), static_cast<uint32>(First->assetId())));
		TestEqual(TEXT("the database name tag is the image's"), UE::RL5Module::Tests::RegistryTag(*Asset, TEXT("DatabaseName")), UE::DNA3Editor::TextOf(Descriptor.databaseName()));
		TestEqual(TEXT("the asset name tag is the image's"), UE::RL5Module::Tests::RegistryTag(*Asset, TEXT("AssetName")), UE::DNA3Editor::TextOf(Descriptor.assetName()));
		TestEqual(TEXT("the image size tag is the image's"), UE::RL5Module::Tests::RegistryTag(*Asset, TEXT("ImageSize")), FString::FromInt(Stored->GetBytes().Num()));
		if (TestNotNull(TEXT("the import made its import data"), Asset->AssetImportData.Get()))
		{
			const FDNA3CoordinateSystem& Recorded = Asset->AssetImportData->CoordinateSystem;
			AddInfo(FString::Printf(TEXT("the suite image stores the rotation sequence %s"), *UEnum::GetDisplayValueAsText(static_cast<EDNA3RotationSequence>(Descriptor.rotationSequence())).ToString()));
			TestNotEqual(TEXT("which is not the member's default: the record below is a write"), static_cast<int32>(Descriptor.rotationSequence()), static_cast<int32>(FDNA3CoordinateSystem().RotationSequence));
			TestEqual(TEXT("the import data records the stored descriptor's rotation sequence"), static_cast<int32>(Recorded.RotationSequence), static_cast<int32>(Descriptor.rotationSequence()));
			FDNA3CoordinateSystem OtherSequence = Recorded;
			OtherSequence.RotationSequence = Recorded.RotationSequence == EDNA3RotationSequence::ZYX ? EDNA3RotationSequence::XYZ : EDNA3RotationSequence::ZYX;
			TestTrue(TEXT("a system that differs in its rotation sequence alone is equal: the sequence is no request"), OtherSequence == Recorded);
		}
	}
	TestTrue(TEXT("the LOD count is declared"), FCString::Atoi(*UE::RL5Module::Tests::RegistryTag(*Asset, TEXT("NumLODs"))) > 0);
	Release(Asset);
	return true;
}

// A legacy file's bytes through the converter define the objects its DNA3Tools-converted twin in the suite defines.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetImportsALegacyDNAThroughDNA3Tools,
	"RigLogic5.DNA3.Import.LegacyDNAConvertsToTheSuiteTwinsObjectCensus",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetImportsALegacyDNAThroughDNA3Tools::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor;
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}

	UDNA3Asset* Converted = ConvertFile(*this, LegacyPath, TEXT("ConvertedLegacy"));
	UDNA3Asset* Twin = ImportThroughFactory(*this, TwinPath, TEXT("SuiteTwin"));
	if (Converted == nullptr || Twin == nullptr)
	{
		Release(Converted);
		Release(Twin);
		return false;
	}
	TestEqual(TEXT("a converted file's import data records the converter's revision"), Converted->AssetImportData != nullptr ? Converted->AssetImportData->DNA3ToolsRevision : FString(), FString(TEXT(DNA3LIB_DNA3TOOLS_REVISION)));
	TestTrue(TEXT("and no object it was converted from"), Converted->AssetImportData != nullptr && Converted->AssetImportData->ConvertedFrom.IsNull());
	// Imported as the factory imports a source, through ImportAt, which records the file CanReimport reads.
	{
		TArray<uint8> Legacy;
		UPackage* Package = CreatePackage(TEXT("/Temp/RigLogic5Tests/ConvertedLegacyImported"));
		Package->SetFlags(RF_Transient);
		UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
		UDNA3Asset* Imported = FFileHelper::LoadFileToArray(Legacy, *LegacyPath)
			? Factory->ImportInteractive(FDNA3LegacyDNAConverter().ConvertSource(LegacyPath, Legacy), *GetDefault<UDNA3ImportOptions>(), UDNA3Asset::StaticClass(), [Package]() -> UObject* { return Package; },
				TEXT("ConvertedLegacyImported"), RF_Public | RF_Standalone | RF_Transient, nullptr, nullptr).Asset
			: nullptr;
		TArray<FString> Files;
		TestTrue(TEXT("and, imported as the factory imports, no file to reimport from: the factory reads no legacy DNA file"), Imported != nullptr && !Factory->CanReimport(Imported, Files));
		Release(Imported);
	}

	const TSharedPtr<const FDNA3Image> ConvertedImage = Converted->GetImage();
	const TSharedPtr<const FDNA3Image> TwinImage = Twin->GetImage();
	if (TestTrue(TEXT("both images load"), ConvertedImage.IsValid() && TwinImage.IsValid()))
	{
		TestEqual(TEXT("fragment count"), UE::RL5Module::Tests::RegistryTag(*Converted, TEXT("NumFragments")), UE::RL5Module::Tests::RegistryTag(*Twin, TEXT("NumFragments")));
		TestEqual(TEXT("LOD count"), UE::RL5Module::Tests::RegistryTag(*Converted, TEXT("NumLODs")), UE::RL5Module::Tests::RegistryTag(*Twin, TEXT("NumLODs")));
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedConverted = ConvertedImage->TryLock();
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedTwin = TwinImage->TryLock();
		TestTrue(TEXT("the converted rig defines joints"), CountDefinedObjects(LockedConverted->GetDNA(), dna3::objects::Joint) > 0);
		for (const n2io::ObjectType CensusType : CensusTypes)
		{
			TestEqual(*FString::Printf(TEXT("objects of type 0x%02X"), static_cast<uint32>(CensusType.value)),
				CountDefinedObjects(LockedConverted->GetDNA(), CensusType),
				CountDefinedObjects(LockedTwin->GetDNA(), CensusType));
		}
	}
	Release(Converted);
	Release(Twin);
	return true;
}

// A refused import - a truncated image, an asset id the image does not hold - leaves every serialized byte of the asset as it was.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetRefusedImportLeavesTheAssetAsItWas,
	"RigLogic5.DNA3.Import.RefusedImportLeavesTheAssetAsItWas",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetRefusedImportLeavesTheAssetAsItWas::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor;
	using namespace UE::DNA3Editor::Tests;

	const FString Path = FirstSuiteImage(*this);
	if (Path.IsEmpty())
	{
		return true;
	}

	UDNA3Asset* Asset = ImportThroughFactory(*this, Path, TEXT("RefusedImports"));
	if (Asset == nullptr)
	{
		return false;
	}
	const TArray<uint8> Before = SerializedState(*Asset);
	TestTrue(TEXT("the asset serializes"), Before.Num() > 0);

	// Each refusal logs its reason as an error; a refusal that logs another reason, or none, fails the test.
	AddExpectedError(TEXT("the image failed the load gates"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("the image holds no asset"), EAutomationExpectedErrorFlags::Contains, 1);

	TArray<uint8> Bytes;
	if (TestTrue(TEXT("the suite file reads"), FFileHelper::LoadFileToArray(Bytes, *Path)))
	{
		Bytes.SetNum(Bytes.Num() / 2);
		const FString TruncatedPath = FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("RigLogic5Tests"), TEXT("Truncated.dna3"));
		if (TestTrue(TEXT("the truncated file writes"), FFileHelper::SaveArrayToFile(Bytes, *TruncatedPath)))
		{
			TestFalse(TEXT("a truncated image is refused"), UDNA3AssetFactory::ImportFile(TruncatedPath, *GetDefault<UDNA3ImportOptions>(), Asset));
			TestTrue(TEXT("the asset is as it was after the truncated image"), SerializedState(*Asset) == Before);
			IFileManager::Get().Delete(*TruncatedPath);
		}
	}

	UDNA3ImportOptions* Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	Options->AssetId = 0xFFFFFF;
	TestFalse(TEXT("an asset id the image does not hold is refused"), UDNA3AssetFactory::ImportFile(Path, *Options, Asset));
	TestTrue(TEXT("the asset is as it was after the absent asset id"), SerializedState(*Asset) == Before);

	TestTrue(TEXT("the same file imports again"), UDNA3AssetFactory::ImportFile(Path, *GetDefault<UDNA3ImportOptions>(), Asset));
	TestTrue(TEXT("a repeated import of one file serializes identically"), SerializedState(*Asset) == Before);
	Release(Asset);
	return true;
}

// An image that passes the load gates with a broken unit layout is refused by the validation of the image as
// read, before any typed read or conversion of it, and leaves the asset as it was. The image is found, not authored: one word of the
// suite image after another is overwritten until the library's own gates place the result in that class.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetABrokenUnitLayoutIsRefusedAsRead,
	"RigLogic5.DNA3.Import.ABrokenUnitLayoutIsRefusedAsRead",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetABrokenUnitLayoutIsRefusedAsRead::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	const FString Path = FirstSuiteImage(*this);
	if (Path.IsEmpty())
	{
		return true;
	}
	TArray<uint8> Bytes;
	if (!TestTrue(TEXT("the suite file reads"), FFileHelper::LoadFileToArray(Bytes, *Path)))
	{
		return false;
	}

	int32 BrokenAt = INDEX_NONE;
	static constexpr int32 NumWords = 4096;
	for (int32 Word = 0; Word < NumWords && (Word + 1) * 4 <= Bytes.Num() && BrokenAt == INDEX_NONE; ++Word)
	{
		TArray<uint8> Candidate = Bytes;
		FMemory::Memset(Candidate.GetData() + Word * 4, 0xF0, 4);
		const TSharedPtr<FDNA3Image> Image = FDNA3ImageTestSeam::Load(MoveTemp(Candidate)).Image;
		if (Image.IsValid() && !Image->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout))
		{
			BrokenAt = Word * 4;
		}
	}
	if (BrokenAt == INDEX_NONE)
	{
		AddWarning(FString::Printf(TEXT("skipped: no word among the first %d of the suite image breaks its unit layout behind sound load gates"), NumWords));
		return true;
	}
	AddInfo(FString::Printf(TEXT("the word at byte %d breaks the unit layout behind sound load gates"), BrokenAt));
	FMemory::Memset(Bytes.GetData() + BrokenAt, 0xF0, 4);

	UDNA3Asset* Asset = ImportThroughFactory(*this, Path, TEXT("BrokenUnitLayout"));
	if (Asset == nullptr)
	{
		return false;
	}
	const TArray<uint8> Before = SerializedState(*Asset);
	const FString BrokenPath = FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("RigLogic5Tests"), TEXT("BrokenUnitLayout.dna3"));
	if (TestTrue(TEXT("the broken file writes"), FFileHelper::SaveArrayToFile(Bytes, *BrokenPath)))
	{
		AddExpectedError(TEXT("the image as read failed the structural validation gates"), EAutomationExpectedErrorFlags::Contains, 1);
		TestFalse(TEXT("the broken image is refused"), UDNA3AssetFactory::ImportFile(BrokenPath, *GetDefault<UDNA3ImportOptions>(), Asset));
		TestTrue(TEXT("and leaves the asset as it was"), SerializedState(*Asset) == Before);
		IFileManager::Get().Delete(*BrokenPath);
	}
	return true;
}

// A suite image of one asset the semantic validation finds Errors in passes as read and is refused as stored:
// the import's verdict names the image as stored; the file and the asset are as they were.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAnImageWithSemanticErrorsIsRefusedAsStored,
	"RigLogic5.DNA3.Import.AnImageWithSemanticErrorsIsRefusedAsStored",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAnImageWithSemanticErrorsIsRefusedAsStored::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	const FString Valid = FirstSuiteImage(*this);
	if (Valid.IsEmpty())
	{
		return true;
	}
	FString Refused;
	TArray<uint8> RefusedBytes;
	for (const FString& Name : SuiteFileNames(TEXT("dna3"), TEXT("*.dna3")))
	{
		const FString Path = SuitePath(*FPaths::Combine(TEXT("dna3"), Name));
		TArray<uint8> Bytes;
		if (FFileHelper::LoadFileToArray(Bytes, *Path))
		{
			TArray<uint8> Copy = Bytes;
			const TSharedPtr<FDNA3Image> Image = FDNA3ImageTestSeam::Load(MoveTemp(Copy)).Image;
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image.IsValid() ? Image->TryLock() : FDNA3ImageLock<UE::DNA3Module::FFixedResidency>();
			// The default options take an image of one asset alone.
			bool bOneAsset = Image.IsValid();
			if (bOneAsset)
			{
				for (const dna3::Fragment* Fragment : LockedImage->GetDNA().fragments())
				{
					bOneAsset = bOneAsset && Fragment->assetId() == LockedImage->GetDNA().fragments()[0]->assetId();
				}
			}
			if (bOneAsset && LockedImage->GetDNA().validate(dna3::ValidationTier::All) && !dna3algo::validate(LockedImage->GetDNA()))
			{
				Refused = Path;
				RefusedBytes = MoveTemp(Bytes);
				break;
			}
		}
	}
	if (Refused.IsEmpty())
	{
		AddWarning(TEXT("skipped: the suite holds no image of one asset that passes the structural gates and fails the semantic validation"));
		return true;
	}

	UDNA3Asset* Asset = ImportThroughFactory(*this, Valid, TEXT("SemanticErrors"));
	if (Asset == nullptr)
	{
		return false;
	}
	const TArray<uint8> Before = SerializedState(*Asset);
	AddExpectedError(TEXT("the image as stored failed the semantic validation"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("the image as stored: the first error"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("the image is refused"), UDNA3AssetFactory::ImportFile(Refused, *GetDefault<UDNA3ImportOptions>(), Asset));
	TestTrue(TEXT("and leaves the asset as it was"), SerializedState(*Asset) == Before);
	TArray<uint8> After;
	TestTrue(TEXT("and the file as it was"), FFileHelper::LoadFileToArray(After, *Refused) && SameBytes(After, RefusedBytes));
	return true;
}

// One source under the default options and under another coordinate system: each import stores what the
// library's own conversion to that system gives, and the two stored images are one rig (the library takes either
// to the other's bytes); a source already in the options' system is kept as read; a reimport stores the asset's
// own system again; two axes in one direction are refused and leave the asset as it was. The stored image
// declares the rotation sequence the library's detector names for its system, the source's with its axes
// relabelled, and the library refuses any other sequence there and changes nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetIsStoredInTheOptionsCoordinateSystem,
	"RigLogic5.DNA3.Import.TheImageIsStoredInTheOptionsCoordinateSystem",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetIsStoredInTheOptionsCoordinateSystem::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	const FString Path = FirstSuiteImage(*this);
	if (Path.IsEmpty())
	{
		return true;
	}
	TArray<uint8> SourceBytes;
	if (!TestTrue(TEXT("the suite file reads"), FFileHelper::LoadFileToArray(SourceBytes, *Path)))
	{
		return false;
	}
	const TArray<uint8> InDefault = ConvertedByTheLibrary(*this, SourceBytes, DefaultSystem);
	const TArray<uint8> InOther = ConvertedByTheLibrary(*this, SourceBytes, OtherSystem);
	if (!TestTrue(TEXT("the library converts the source to both systems, to different bytes"), InDefault.Num() > 0 && InOther.Num() > 0 && !SameBytes(InDefault, InOther)))
	{
		return false;
	}
	TestTrue(TEXT("the library takes the other system's image to the default system's bytes"), SameBytes(ConvertedByTheLibrary(*this, InOther, DefaultSystem), InDefault));

	const auto Import = [this](const FString& File, const FDNA3CoordinateSystem& System, UDNA3Asset* Asset)
	{
		UDNA3ImportOptions* Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
		Options->CoordinateSystem = System;
		return UDNA3AssetFactory::ImportFile(File, *Options, Asset);
	};
	const auto StoredBytes = [](const UDNA3Asset* Asset)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset->GetImage();
		return Image.IsValid() ? TArray<uint8>(Image->GetBytes()) : TArray<uint8>();
	};

	UDNA3Asset* Default = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	UDNA3Asset* Other = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestTrue(TEXT("the source imports under the default options"), UDNA3AssetFactory::ImportFile(Path, *GetDefault<UDNA3ImportOptions>(), Default));
	TestTrue(TEXT("the source imports under the other system"), Import(Path, OtherSystemOption(), Other));
	TestTrue(TEXT("the default options store the library's conversion to the default system"), SameBytes(StoredBytes(Default), InDefault));
	TestTrue(TEXT("the other system's options store the library's conversion to it"), SameBytes(StoredBytes(Other), InOther));
	TestTrue(TEXT("the default system is recorded"), Default->AssetImportData != nullptr && Default->AssetImportData->CoordinateSystem == FDNA3CoordinateSystem());
	TestTrue(TEXT("the other system is recorded"), Other->AssetImportData != nullptr && Other->AssetImportData->CoordinateSystem == OtherSystemOption());
	if (const TSharedPtr<const FDNA3Image> Image = Other->GetImage())
	{
		TestTrue(TEXT("the other system's image declares it"), Declares(Image->TryLock(), OtherSystem));
	}

	// The rotation sequence, read back from the stored images.
	{
		const TSharedPtr<FDNA3Image> Source = FDNA3ImageTestSeam::Load(TArray<uint8>(SourceBytes)).Image;
		const TSharedPtr<const FDNA3Image> InDefaultImage = Default->GetImage();
		const TSharedPtr<const FDNA3Image> InOtherImage = Other->GetImage();
		if (TestTrue(TEXT("the source and the two stored images load"), Source.IsValid() && InDefaultImage.IsValid() && InOtherImage.IsValid()))
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedSource = Source->TryLock();
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedInDefault = InDefaultImage->TryLock();
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedInOther = InOtherImage->TryLock();
			const dna3::Descriptor<dna3::ReadOnly> Declared = LockedSource->GetDNA().fragments()[0]->descriptor();
			const tdm::coord_sys SourceAxes = Declared.coordinateSystem();
			const tdm::rot_seq SourceSequence = Declared.rotationSequence();
			const tdm::rot_seq DefaultSequence = LockedInDefault->GetDNA().fragments()[0]->descriptor().rotationSequence();
			const tdm::rot_seq OtherSequence = LockedInOther->GetDNA().fragments()[0]->descriptor().rotationSequence();
			AddInfo(FString::Printf(TEXT("rotation sequences [0 xyz, 1 xzy, 2 yxz, 3 yzx, 4 zxy, 5 zyx]: the source declares %d in axes (%d, %d, %d); stored in the default system %d, in the other %d"),
				static_cast<int32>(SourceSequence), static_cast<int32>(SourceAxes.x), static_cast<int32>(SourceAxes.y), static_cast<int32>(SourceAxes.z),
				static_cast<int32>(DefaultSequence), static_cast<int32>(OtherSequence)));
			TestTrue(TEXT("the default system's image declares the sequence the detector names"), DefaultSequence == dna3algo::detectRotationSequence(SourceAxes, SourceSequence, DefaultSystem.Axes));
			TestTrue(TEXT("the other system's image declares the sequence the detector names"), OtherSequence == dna3algo::detectRotationSequence(SourceAxes, SourceSequence, OtherSystem.Axes));
			// A rig authored XYZ with Y up and Z front: Y and Z change places in the default system and keep
			// theirs in the other.
			if (SourceSequence == tdm::rot_seq::xyz && SourceAxes == tdm::coord_sys{tdm::axis_dir::left, tdm::axis_dir::up, tdm::axis_dir::front})
			{
				TestTrue(TEXT("an XYZ rig with Y up and Z front is stored XZY in the default system"), DefaultSequence == tdm::rot_seq::xzy);
				TestTrue(TEXT("and XYZ in a system that keeps its axes' places"), OtherSequence == tdm::rot_seq::xyz);
			}

			// The library takes no other sequence: twin loads, one asked for the source's own sequence in the
			// default system, save the same bytes.
			if (DefaultSequence != SourceSequence)
			{
				pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
				pma::ScopedPtr<dna3::DNA> Twins[2] = {pma::makeScoped<dna3::DNA>(MemRes), pma::makeScoped<dna3::DNA>(MemRes)};
				TArray<uint8> Saved[2];
				bool bSaved = true;
				for (int32 Twin = 0; Twin < 2; ++Twin)
				{
					pma::ScopedPtr<trio::MemoryStream> In = pma::makeScoped<trio::MemoryStream>(MemRes);
					pma::ScopedPtr<trio::MemoryStream> Out = pma::makeScoped<trio::MemoryStream>(MemRes);
					bSaved = bSaved && In->write(reinterpret_cast<const char*>(SourceBytes.GetData()), static_cast<std::size_t>(SourceBytes.Num())) && In->seek(0) && Twins[Twin]->load(In.get());
					if (bSaved && Twin == 1)
					{
						const dna3algo::Result Refused = dna3algo::convertCoordinateSystem(Twins[Twin].get(), DefaultSystem.Axes, SourceSequence, DefaultSystem.Signs, dna3::FaceWinding::CW, MemRes);
						TestTrue(TEXT("the library refuses the source's own sequence in the default system as an invalid rotation sequence"), Refused.status == dna3algo::Status::InvalidRotationSequence);
					}
					bSaved = bSaved && Twins[Twin]->save(Out.get(), dna3::SavePolicy::Canonical);
					if (bSaved)
					{
						Saved[Twin].Append(reinterpret_cast<const uint8*>(Out->mappedData()), static_cast<int32>(Out->mappedSize()));
					}
				}
				TestTrue(TEXT("and the refused image saves the bytes of one never asked"), bSaved && Saved[0].Num() > 0 && SameBytes(Saved[0], Saved[1]));
			}
		}
	}

	// A source that is already in the options' system: the stored bytes are the file's.
	const FString ConvertedPath = FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("RigLogic5Tests"), TEXT("InDefault.dna3"));
	if (TestTrue(TEXT("the converted file writes"), FFileHelper::SaveArrayToFile(InDefault, *ConvertedPath)))
	{
		UDNA3Asset* Kept = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		TestTrue(TEXT("a source in the options' system imports"), UDNA3AssetFactory::ImportFile(ConvertedPath, *GetDefault<UDNA3ImportOptions>(), Kept));
		TestTrue(TEXT("and is kept as read"), SameBytes(StoredBytes(Kept), InDefault));

		// A reimport takes no options: the asset's own system decides, whatever the source declares.
		UDNA3AssetImportData* OtherImportData = Other->AssetImportData.Get();
		if (!TestNotNull(TEXT("the other system's import data"), OtherImportData))
		{
			return false;
		}
		OtherImportData->Update(ConvertedPath);
		UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
		TestTrue(TEXT("the other system's asset reimports from the default system's file"), Factory->Reimport(Other) == EReimportResult::Succeeded);
		TestTrue(TEXT("it is still recorded in its own system"), Other->AssetImportData != nullptr && Other->AssetImportData->CoordinateSystem == OtherSystemOption());
		TestTrue(TEXT("and stores that system's conversion again"), SameBytes(StoredBytes(Other), InOther));
		IFileManager::Get().Delete(*ConvertedPath);
		Kept->MarkAsGarbage();
	}

	// Two axes in one direction span no system.
	FDNA3CoordinateSystem NoSystem;
	NoSystem.YAxis = NoSystem.XAxis;
	const TArray<uint8> Before = SerializedState(*Default);
	AddExpectedError(TEXT("the coordinate system conversion refused the image"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("an import into no system is refused"), Import(Path, NoSystem, Default));
	TestTrue(TEXT("and leaves the asset as it was"), SerializedState(*Default) == Before);

	Default->MarkAsGarbage();
	Other->MarkAsGarbage();
	return true;
}

// Twin duplicates of one asset: the one holding the bytes as stored hands out its image; the one holding them
// with their header overwritten hands out none, logs its one line and is whole again after a reimport. A
// duplicate reads its image anew, as a loaded package does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetThatHandsOutNoImageIsWholeAfterAReimport,
	"RigLogic5.DNA3.Asset.AnAssetThatHandsOutNoImageIsWholeAgainAfterAReimport",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetThatHandsOutNoImageIsWholeAfterAReimport::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	const FString Path = FirstSuiteImage(*this);
	if (Path.IsEmpty())
	{
		return true;
	}

	UDNA3Asset* Asset = ImportThroughFactory(*this, Path, TEXT("HeaderTwins"));
	if (Asset == nullptr)
	{
		return false;
	}
	const TSharedPtr<const FDNA3Image> Stored = Asset->GetImage();

	UDNA3Asset* Same = DuplicateObject<UDNA3Asset>(Asset, GetTransientPackage());
	const TSharedPtr<const FDNA3Image> SameImage = Same->GetImage();
	TestTrue(TEXT("a duplicate holding the bytes as stored hands out its image"), SameImage.IsValid());
	TestTrue(TEXT("and it is another reading of the same bytes"),
		Stored.IsValid() && SameImage.IsValid() && SameImage != Stored &&
		SameImage->GetBytes().Num() == Stored->GetBytes().Num() &&
		FMemory::Memcmp(SameImage->GetBytes().GetData(), Stored->GetBytes().GetData(), Stored->GetBytes().Num()) == 0);

	UDNA3Asset* Other = DuplicateObject<UDNA3Asset>(Asset, GetTransientPackage());
	// Exactly once: the load initializes the image and logs the line, a question reads and logs nothing.
	AddExpectedError(TEXT("import or convert the asset again"), EAutomationExpectedErrorFlags::Contains, 1);
	if (UE::RL5Module::Tests::LoadInPlace(*this, *Other, *Other, UE::RL5Module::Tests::BreakTheHeader))
	{
		TestFalse(TEXT("a duplicate whose bytes the load gates refuse hands out no image"), Other->GetImage().IsValid());
		TestFalse(TEXT("asked again, it hands out none"), Other->GetImage().IsValid());
		TestEqual(TEXT("the refused asset still holds as many bytes"), FDNA3AssetTestSeam::GetBulkData(*Other)->GetImageSize(), static_cast<int64>(Stored.IsValid() ? Stored->GetBytes().Num() : -1));

		TestTrue(TEXT("the refused asset re-imports"), UDNA3AssetFactory::ImportFile(Path, *GetDefault<UDNA3ImportOptions>(), Other));
		TestTrue(TEXT("and hands out its image"), Other->GetImage().IsValid());
		TestTrue(TEXT("holding the bytes its twin holds"), Stored.IsValid() && SameBytes(ImageBytes(Other), Stored->GetBytes()));
	}

	Same->MarkAsGarbage();
	Other->MarkAsGarbage();
	Release(Asset);
	return true;
}

// A legacy .dna file is left to the RigLogic plugin: this plugin's factory names .dna3 alone, no factory and
// no Interchange translator that claims a .dna file is of this plugin's modules, and the factory refuses one
// handed to it, making and changing nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetALegacyFileIsLeftToTheLegacyPlugin,
	"RigLogic5.DNA3.Import.ALegacyFileIsLeftToTheLegacyPlugin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetALegacyFileIsLeftToTheLegacyPlugin::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	TArray<FString> Extensions;
	GetDefault<UDNA3AssetFactory>()->GetSupportedFileExtensions(Extensions);
	TestTrue(TEXT("the factory names .dna3 files alone"), Extensions.Num() == 1 && Extensions[0] == TEXT("dna3"));
	TestFalse(TEXT("and cannot import a .dna file"), GetMutableDefault<UDNA3AssetFactory>()->FactoryCanImport(TEXT("Rig.dna")));
	TestTrue(TEXT("and can a .dna3 file"), GetMutableDefault<UDNA3AssetFactory>()->FactoryCanImport(TEXT("Rig.dna3")));

	TArray<FString> Modules;
	if (const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("RigLogic5")))
	{
		for (const FModuleDescriptor& Module : Plugin->GetDescriptor().Modules)
		{
			Modules.Add(TEXT("/Script/") + Module.Name.ToString());
		}
	}
	TestTrue(TEXT("the plugin's descriptor names its modules"), Modules.Contains(TEXT("/Script/DNA3Editor")));
	const auto IsOfThisPlugin = [&Modules](const UClass* Class)
	{
		return Modules.Contains(Class->GetOutermost()->GetName());
	};
	FString Claiming;
	for (TObjectIterator<UClass> Class; Class; ++Class)
	{
		if (Class->IsChildOf(UFactory::StaticClass()) && !Class->HasAnyClassFlags(CLASS_Abstract))
		{
			const UFactory* Factory = Class->GetDefaultObject<UFactory>();
			TArray<FString> Claimed;
			Factory->GetSupportedFileExtensions(Claimed);
			if (Factory->bEditorImport && Claimed.Contains(TEXT("dna")))
			{
				Claiming += (Claiming.IsEmpty() ? TEXT("") : TEXT(", ")) + Class->GetPathName();
				TestFalse(*FString::Printf(TEXT("%s, which claims .dna files, is of this plugin"), *Class->GetName()), IsOfThisPlugin(*Class));
			}
		}
	}

	const FString LegacyFile = FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("RigLogic5Tests"), TEXT("Unclaimed.dna"));
	const TArray<uint8> Bytes = {uint8('D'), uint8('N'), uint8('A')};
	if (!TestTrue(TEXT("the file writes"), FFileHelper::SaveArrayToFile(Bytes, *LegacyFile)))
	{
		return false;
	}
	const UInterchangeTranslatorBase* Translator = UInterchangeManager::GetInterchangeManager().GetTranslatorForSourceData(UInterchangeManager::CreateSourceData(LegacyFile));
	TestTrue(TEXT("Interchange's translator for a .dna file, where it has one, is none of this plugin's"), Translator == nullptr || !IsOfThisPlugin(Translator->GetClass()));
	AddInfo(FString::Printf(TEXT("factories claiming .dna files: %s; Interchange's translator for one: %s"),
		Claiming.IsEmpty() ? TEXT("none") : *Claiming, Translator != nullptr ? *Translator->GetClass()->GetPathName() : TEXT("none")));

	AddExpectedError(TEXT("not a .dna3 file"), EAutomationExpectedErrorFlags::Contains, 2);
	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	UAssetImportTask* Task = NewObject<UAssetImportTask>(GetTransientPackage());
	Task->bAutomated = true;
	Task->Filename = LegacyFile;
	Factory->AssetImportTask = Task;
	UPackage* Package = CreatePackage(TEXT("/Temp/RigLogic5Tests/Unclaimed"));
	Package->SetFlags(RF_Transient);
	bool bCancelled = false;
	TestNull(TEXT("the factory makes nothing of a .dna file handed to it"), Factory->ImportObject(UDNA3Asset::StaticClass(), Package, TEXT("Unclaimed"), RF_Public | RF_Standalone | RF_Transient, LegacyFile, nullptr, bCancelled));
	TestFalse(TEXT("and leaves nothing at the destination"), HoldsAnObject(TEXT("/Temp/RigLogic5Tests/Unclaimed"), TEXT("Unclaimed")));

	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const TArray<uint8> Before = SerializedState(*Asset);
	TestFalse(TEXT("nor does ImportFile"), UDNA3AssetFactory::ImportFile(LegacyFile, *GetDefault<UDNA3ImportOptions>(), Asset));
	TestTrue(TEXT("which leaves the asset as it was"), SerializedState(*Asset) == Before);
	IFileManager::Get().Delete(*LegacyFile);
	return true;
}

// A legacy DNA asset converts into a DNA3 asset beside itself, named after it, in the coordinate system the
// legacy asset's configuration names, recording the converter and no file to reimport from; it defines the objects
// the same file's bytes define when converted and stored in that system; converted again, the same asset takes
// the same bytes; a skeletal mesh carrying the legacy asset converts the same DNA beside itself, and so does
// one carrying the RigLogic plugin's older legacy asset user data.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetALegacyAssetConvertsBesideItself,
	"RigLogic5.DNA3.Convert.ALegacyAssetConvertsBesideItself",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetALegacyAssetConvertsBesideItself::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor;
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	UDNA* Legacy = MakeLegacyAsset(*this, LegacyPath, TEXT("LegacyObject"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform));
	if (Legacy == nullptr)
	{
		return false;
	}
	TestTrue(TEXT("the legacy asset carries a legacy DNA"), FDNA3LegacyDNAConverter::HasLegacyDNA(Legacy));

	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	UDNA3Asset* Converted = FDNA3LegacyDNAConverter().Convert(Legacy, *Factory).Asset;
	if (!TestNotNull(TEXT("the legacy asset converts"), Converted))
	{
		Release(Legacy);
		return false;
	}
	TestEqual(TEXT("the DNA3 asset is named after the legacy asset"), Converted->GetName(), FString(TEXT("LegacyObject_DNA3")));
	TestEqual(TEXT("in a package beside it"), Converted->GetOutermost()->GetName(), FString(TEXT("/Temp/RigLogic5Tests/LegacyObject_DNA3")));
	TestTrue(TEXT("import data source"), Converted->AssetImportData != nullptr && !Converted->AssetImportData->ConvertedFrom.IsNull());
	TestEqual(TEXT("import data converter revision"), Converted->AssetImportData != nullptr ? Converted->AssetImportData->DNA3ToolsRevision : FString(), FString(TEXT(DNA3LIB_DNA3TOOLS_REVISION)));
	TArray<FString> Files;
	TestFalse(TEXT("it records no file to reimport from"), Factory->CanReimport(Converted, Files));
	TestTrue(TEXT("its import data names the legacy asset's system"), Converted->AssetImportData != nullptr && Converted->AssetImportData->CoordinateSystem == OtherSystemOption());
	const TSharedPtr<const FDNA3Image> Stored = Converted->GetImage();
	TestTrue(TEXT("which its stored image declares"), Stored.IsValid() && Declares(Stored->TryLock(), OtherSystem));

	UDNA3ImportOptions* InThatSystem = NewObject<UDNA3ImportOptions>(GetTransientPackage());
	InThatSystem->CoordinateSystem = OtherSystemOption();
	UDNA3Asset* OfTheFile = ConvertFile(*this, LegacyPath, TEXT("LegacyFile"), InThatSystem);
	if (OfTheFile == nullptr)
	{
		Release(Converted);
		Release(Legacy);
		return false;
	}
	const TSharedPtr<const FDNA3Image> FileImage = OfTheFile->GetImage();
	if (TestTrue(TEXT("the file's bytes convert into that system"), Stored.IsValid() && FileImage.IsValid()))
	{
		TestEqual(TEXT("fragment count"), UE::RL5Module::Tests::RegistryTag(*Converted, TEXT("NumFragments")), UE::RL5Module::Tests::RegistryTag(*OfTheFile, TEXT("NumFragments")));
		TestEqual(TEXT("LOD count"), UE::RL5Module::Tests::RegistryTag(*Converted, TEXT("NumLODs")), UE::RL5Module::Tests::RegistryTag(*OfTheFile, TEXT("NumLODs")));
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedStored = Stored->TryLock();
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedFile = FileImage->TryLock();
		for (const n2io::ObjectType CensusType : CensusTypes)
		{
			TestEqual(*FString::Printf(TEXT("objects of type 0x%02X in the asset's conversion and in the file's"), static_cast<uint32>(CensusType.value)),
				CountDefinedObjects(LockedStored->GetDNA(), CensusType),
				CountDefinedObjects(LockedFile->GetDNA(), CensusType));
		}
	}

	const TArray<uint8> First = ImageBytes(Converted);
	TestTrue(TEXT("converted again, the same asset is converted into"), FDNA3LegacyDNAConverter().Convert(Legacy, *Factory).Asset == Converted);
	TestTrue(TEXT("and stores the same bytes"), First.Num() > 0 && SameBytes(ImageBytes(Converted), First));

	UPackage* MeshPackage = CreatePackage(TEXT("/Temp/RigLogic5Tests/LegacyMesh"));
	MeshPackage->SetFlags(RF_Transient);
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(MeshPackage, TEXT("LegacyMesh"), RF_Public | RF_Standalone | RF_Transient);
	TestFalse(TEXT("a mesh without a legacy asset carries no legacy DNA"), FDNA3LegacyDNAConverter::HasLegacyDNA(Mesh));
	UDNAAssetUserData* UserData = NewObject<UDNAAssetUserData>(Mesh, NAME_None, RF_Transient);
	UserData->DNAAsset = Legacy;
	Mesh->AddAssetUserData(UserData);
	TestTrue(TEXT("a mesh with one does"), FDNA3LegacyDNAConverter::HasLegacyDNA(Mesh));
	UDNA3Asset* OfTheMesh = FDNA3LegacyDNAConverter().Convert(Mesh, *Factory).Asset;
	if (TestNotNull(TEXT("the mesh's legacy DNA converts"), OfTheMesh))
	{
		TestTrue(TEXT("into the legacy asset's own conversion beside the legacy asset, which every mesh naming it shares"), OfTheMesh == Converted);
		TestTrue(TEXT("storing the bytes the legacy asset's own conversion stores"), SameBytes(ImageBytes(OfTheMesh), First));
	}
	UPackage* OlderPackage = CreatePackage(TEXT("/Temp/RigLogic5Tests/LegacyOlderMesh"));
	OlderPackage->SetFlags(RF_Transient);
	USkeletalMesh* OlderMesh = NewObject<USkeletalMesh>(OlderPackage, TEXT("LegacyOlderMesh"), RF_Public | RF_Standalone | RF_Transient);
	UDNAAsset* Older = NewObject<UDNAAsset>(OlderMesh, NAME_None, RF_Transient);
	if (TestTrue(TEXT("the older legacy asset user data initializes from the file"), Older->Init(LegacyPath)))
	{
		OlderMesh->AddAssetUserData(Older);
		UDNA3Asset* OfTheOlder = FDNA3LegacyDNAConverter().Convert(OlderMesh, *Factory).Asset;
		const TSharedPtr<const FDNA3Image> OlderImage = OfTheOlder != nullptr ? OfTheOlder->GetImage() : nullptr;
		if (TestTrue(TEXT("the older legacy object's legacy DNA converts"), OlderImage.IsValid() && FileImage.IsValid()))
		{
			TestEqual(TEXT("to the joints the file's bytes define"), CountDefinedObjects(OlderImage->TryLock()->GetDNA(), dna3::objects::Joint), CountDefinedObjects(FileImage->TryLock()->GetDNA(), dna3::objects::Joint));
		}
		Release(OfTheOlder);
	}
	Release(OlderMesh);
	Release(OfTheMesh);
	Release(Mesh);
	Release(OfTheFile);
	Release(Converted);
	Release(Legacy);
	return true;
}

// A conversion asks as an import does: the dialog's first state is the legacy asset's coordinate system,
// closing it without Import makes nothing, leaves no package and is a cancellation, confirming it makes the
// asset; a legacy object that holds no legacy DNA is refused with one line and nothing made; so is a conversion over
// an asset of the name that is no earlier conversion, which stays as it was.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAConversionAsksAsAnImportDoes,
	"RigLogic5.DNA3.Convert.AConversionAsksAsAnImportDoes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAConversionAsksAsAnImportDoes::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	AddExpectedError(TEXT("holds no legacy DNA to convert"), EAutomationExpectedErrorFlags::Contains, 2);
	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	UPackage* EmptyPackage = CreatePackage(TEXT("/Temp/RigLogic5Tests/LegacyEmpty"));
	EmptyPackage->SetFlags(RF_Transient);
	UDNA* Empty = NewObject<UDNA>(EmptyPackage, TEXT("LegacyEmpty"), RF_Public | RF_Standalone | RF_Transient);
	TestFalse(TEXT("a legacy asset never initialized carries no legacy DNA"), FDNA3LegacyDNAConverter::HasLegacyDNA(Empty));
	const FDNA3ImportResult OfTheEmpty = FDNA3LegacyDNAConverter().Convert(Empty, *Factory);
	TestNull(TEXT("and converts to nothing"), OfTheEmpty.Asset);
	const FDNA3ImportResult OfNothing = FDNA3LegacyDNAConverter().Convert(nullptr, *Factory);
	TestNull(TEXT("as does no legacy object at all"), OfNothing.Asset);
	TestFalse(TEXT("neither is a cancellation"), OfTheEmpty.bOperationCanceled || OfNothing.bOperationCanceled);
	TestFalse(TEXT("and nothing is made beside the empty asset"), HoldsAnObject(TEXT("/Temp/RigLogic5Tests/LegacyEmpty_DNA3"), TEXT("LegacyEmpty_DNA3")));
	Release(Empty);

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	UDNA* Legacy = MakeLegacyAsset(*this, LegacyPath, TEXT("LegacyAsked"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform));
	if (Legacy == nullptr)
	{
		return false;
	}
	int32 NumShown = 0;
	bool bFirstStateIsTheLegacySystem = false;
	bool bCouldImport = false;
	bool bConfirm = false;
	Factory->DialogPresenter = [&](FDNA3ImportDialogModel& Model)
	{
		++NumShown;
		bFirstStateIsTheLegacySystem = Model.GetCoordinateSystem() == OtherSystemOption();
		bCouldImport = Model.CanImport();
		return bConfirm;
	};
	const FDNA3ImportResult Closed = FDNA3LegacyDNAConverter().Convert(Legacy, *Factory);
	TestNull(TEXT("a dialog closed without Import converts nothing"), Closed.Asset);
	TestTrue(TEXT("which is a cancellation"), Closed.bOperationCanceled);
	TestEqual(TEXT("the dialog is shown once"), NumShown, 1);
	TestTrue(TEXT("over a source it could have imported"), bCouldImport);
	TestTrue(TEXT("its first state the legacy asset's coordinate system"), bFirstStateIsTheLegacySystem);
	TestFalse(TEXT("and no package is left beside the legacy asset"), PackageStands(TEXT("/Temp/RigLogic5Tests/LegacyAsked_DNA3")));

	bConfirm = true;
	const FDNA3ImportResult Confirmed = FDNA3LegacyDNAConverter().Convert(Legacy, *Factory);
	UDNA3Asset* Converted = Confirmed.Asset;
	Factory->DialogPresenter = nullptr;
	TestNotNull(TEXT("a dialog confirmed converts"), Converted);
	TestFalse(TEXT("and is no cancellation"), Confirmed.bOperationCanceled);
	TestEqual(TEXT("the dialog is shown again"), NumShown, 2);
	TestTrue(TEXT("the asset is stored in the legacy asset's system"), Converted != nullptr && Converted->AssetImportData != nullptr && Converted->AssetImportData->CoordinateSystem == OtherSystemOption());
	Release(Converted);
	Release(Legacy);

	UDNA* Taken = MakeLegacyAsset(*this, LegacyPath, TEXT("LegacyTaken"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform));
	UDNA3Asset* Held = ImportThroughFactory(*this, TwinPath, TEXT("LegacyTaken_DNA3"));
	if (Taken != nullptr && Held != nullptr)
	{
		const TArray<uint8> Before = ImageBytes(Held);
		AddExpectedError(TEXT("is no conversion of a legacy DNA"), EAutomationExpectedErrorFlags::Contains, 1);
		const FDNA3ImportResult OverTheImported = FDNA3LegacyDNAConverter().Convert(Taken, *Factory);
		TestNull(TEXT("a legacy asset whose DNA3 name an imported asset bears converts to nothing"), OverTheImported.Asset);
		TestFalse(TEXT("which is no cancellation"), OverTheImported.bOperationCanceled);
		TestTrue(TEXT("and the imported asset keeps its bytes"), Before.Num() > 0 && SameBytes(ImageBytes(Held), Before));
		TArray<FString> Files;
		TestTrue(TEXT("and the file it reimports from"), Factory->CanReimport(Held, Files) && Files.Num() == 1);
	}
	Release(Held);
	Release(Taken);
	return true;
}

// A conversion refused at its own checks makes no package and changes none: a legacy object holding no legacy DNA
// leaves no package beside it, and one whose DNA3 name an object that is no conversion bears leaves that object's
// package as it stood - not made transient as the legacy object's own package is.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetARefusedConversionLeavesNoPackage,
	"RigLogic5.DNA3.Convert.ARefusedConversionLeavesNoPackage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetARefusedConversionLeavesNoPackage::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	AddExpectedError(TEXT("holds no legacy DNA to convert"), EAutomationExpectedErrorFlags::Contains, 1);
	UPackage* EmptyPackage = CreatePackage(TEXT("/Temp/RigLogic5Tests/LegacyNone"));
	EmptyPackage->SetFlags(RF_Transient);
	UDNA* Empty = NewObject<UDNA>(EmptyPackage, TEXT("LegacyNone"), RF_Public | RF_Standalone | RF_Transient);
	TestNull(TEXT("a legacy asset holding no legacy DNA converts to nothing"), FDNA3LegacyDNAConverter().Convert(Empty, *Factory).Asset);
	TestFalse(TEXT("and leaves no package beside it"), PackageStands(TEXT("/Temp/RigLogic5Tests/LegacyNone_DNA3")));
	Release(Empty);

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	UDNA* Legacy = MakeLegacyAsset(*this, LegacyPath, TEXT("LegacyBorne"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform));
	if (Legacy == nullptr)
	{
		return false;
	}
	UPackage* Standing = CreatePackage(TEXT("/Temp/RigLogic5Tests/LegacyBorne_DNA3"));
	UObject* Bearer = NewObject<UDNA3ImportOptions>(Standing, TEXT("LegacyBorne_DNA3"), RF_Public | RF_Standalone | RF_Transient);
	const EObjectFlags StoodWith = Standing->GetFlags();
	TestTrue(TEXT("the legacy asset's own package is transient, the one standing at the name is not"), Legacy->GetOutermost()->HasAnyFlags(RF_Transient) && !Standing->HasAnyFlags(RF_Transient));
	AddExpectedError(TEXT("is no conversion of a legacy DNA"), EAutomationExpectedErrorFlags::Contains, 1);
	TestNull(TEXT("a legacy asset whose DNA3 name an object that is no conversion bears converts to nothing"), FDNA3LegacyDNAConverter().Convert(Legacy, *Factory).Asset);
	TestEqual(TEXT("and leaves the package standing at the name as it stood"), static_cast<uint32>(Standing->GetFlags()), static_cast<uint32>(StoodWith));
	Release(Bearer);
	Standing->MarkAsGarbage();
	Release(Legacy);
	return true;
}

// A dialog closed without Import makes no package at all, not even one left as garbage for a later conversion to
// take up; the conversion confirmed after it makes the package and the asset.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetADialogClosedWithoutAnImportLeavesNoPackage,
	"RigLogic5.DNA3.Convert.ADialogClosedWithoutAnImportLeavesNoPackage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetADialogClosedWithoutAnImportLeavesNoPackage::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	UDNA* Legacy = MakeLegacyAsset(*this, LegacyPath, TEXT("LegacyClosed"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform));
	if (Legacy == nullptr)
	{
		return false;
	}
	const FName PackageName(TEXT("/Temp/RigLogic5Tests/LegacyClosed_DNA3"));
	const auto AnyPackageAt = [&PackageName]()
	{
		return StaticFindObjectFast(UPackage::StaticClass(), nullptr, PackageName, EFindObjectFlags::None, RF_NoFlags, EInternalObjectFlags::None) != nullptr;
	};
	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	bool bConfirm = false;
	Factory->DialogPresenter = [&bConfirm](FDNA3ImportDialogModel&) { return bConfirm; };
	TestFalse(TEXT("no package stands at the name before the conversion"), AnyPackageAt());
	const FDNA3ImportResult Closed = FDNA3LegacyDNAConverter().Convert(Legacy, *Factory);
	TestTrue(TEXT("a dialog closed without Import is a cancellation that makes nothing"), Closed.bOperationCanceled && Closed.Asset == nullptr);
	TestFalse(TEXT("and leaves no package at the name, garbage or not"), AnyPackageAt());

	bConfirm = true;
	const FDNA3ImportResult Confirmed = FDNA3LegacyDNAConverter().Convert(Legacy, *Factory);
	Factory->DialogPresenter = nullptr;
	TestTrue(TEXT("confirmed, the conversion makes a new asset"), Confirmed.Asset != nullptr && Confirmed.bCreated && !Confirmed.bOperationCanceled);
	TestTrue(TEXT("in a package it made at the name"), Confirmed.Asset != nullptr && Confirmed.Asset->GetOutermost()->GetFName() == PackageName);
	Release(Confirmed.Asset);
	Release(Legacy);
	return true;
}

// The details of a whole image count the objects of each fragment; those of a streamed one, under
// a.RigLogic5.StreamInEditor, show the same fragment rows and no object row, every unit fetched included.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetTheDetailsOfAStreamedImageCountNoObject,
	"RigLogic5.DNA3.Asset.TheDetailsOfAStreamedImageCountNoObject",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetTheDetailsOfAStreamedImageCountNoObject::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	// The fragment rows' names, and the number of object rows.
	const auto RowsOf = [](const UDNA3Asset& Asset, TArray<FString>& OutFragments)
	{
		int32 NumObjectRows = 0;
		for (const FDNA3AssetDetailsRow& Row : FDNA3AssetDetails::MakeRows(Asset))
		{
			if (Row.Name.ToString().StartsWith(TEXT("Asset ")))
			{
				OutFragments.Add(Row.Name.ToString());
			}
			else if (Row.Group.IsEmpty())
			{
				++NumObjectRows;
			}
		}
		return NumObjectRows;
	};
	TArray<FString> WholeFragments;
	int32 NumWholeObjectRows = 0;
	{
		FStreamedAsset Whole;
		if (Bytes.IsEmpty() || !Whole.Store(*this, TEXT("DetailsWhole"), Bytes))
		{
			return false;
		}
		TestTrue(TEXT("whole in an editor, the asset hands out its whole image"), Whole.Asset->GetImage().IsValid() && !Whole.Asset->GetImage()->IsStreamed());
		NumWholeObjectRows = RowsOf(*Whole.Asset, WholeFragments);
	}
	const FStreamInEditor AsAGame;
	FStreamedAsset Streamed;
	if (!TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable) || !Streamed.Store(*this, TEXT("DetailsStreamed"), Bytes))
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = Streamed.Asset->GetImage();
	if (!TestTrue(TEXT("under it, the asset hands out a streamed image"), Image.IsValid() && Image->IsStreamed()))
	{
		return false;
	}
	// Every unit resident, as behind a fetch no residency's task has validated yet.
	const auto FetchEveryUnit = [&Image]()
	{
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image->TryLockToFetch();
		const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
		if (Locked.IsValid())
		{
			Locked.ExpectFetch(Fetched).Fetch(nullptr, Fetched);
		}
		return Locked.IsValid() && WaitUntil([&Fetched]() { return Fetched.IsCompleted(); }) && Locked.Commit() == n2io::ReadResult::Status::Done;
	};
	if (!TestTrue(TEXT("a fetch of every unit lands and commits Done"), FetchEveryUnit()))
	{
		return false;
	}
	TArray<FString> StreamedFragments;
	const int32 NumStreamedObjectRows = RowsOf(*Streamed.Asset, StreamedFragments);
	TestTrue(TEXT("the whole image's details count its objects"), NumWholeObjectRows > 0 && WholeFragments.Num() > 0);
	TestTrue(TEXT("the streamed image's show the same fragment rows and no object row"), StreamedFragments == WholeFragments && NumStreamedObjectRows == 0);
	return true;
}

// While a streamed image is locked - by its residency's task, or here by the test - the details panel shows
// the one row saying it is being read, and the registry tags answer what the asset's import data holds of
// its image, as with no locked image standing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetALockedImageShowsOneRowAndItsCapturedTags,
	"RigLogic5.DNA3.Asset.ALockedImageShowsOneDetailsRowAndItsCapturedTags",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetALockedImageShowsOneRowAndItsCapturedTags::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const FStreamInEditor AsAGame;
	FStreamedAsset Streamed;
	if (Bytes.IsEmpty() || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable) || !Streamed.Store(*this, TEXT("DetailsLocked"), Bytes))
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = Streamed.Asset->GetImage();
	if (!TestTrue(TEXT("under it, the asset hands out a streamed image"), Image.IsValid() && Image->IsStreamed()))
	{
		return false;
	}
	const auto TagsOf = [](const UDNA3Asset& Asset)
	{
		const FAssetData Data(&Asset);
		TArray<FString> Values;
		for (const TCHAR* Name : {TEXT("DatabaseId"), TEXT("DatabaseName"), TEXT("AssetId"), TEXT("AssetName"), TEXT("NumLODs"), TEXT("NumFragments")})
		{
			FString Value;
			Values.Add(Data.GetTagValue(FName(Name), Value) ? Value : FString(TEXT("(absent)")));
		}
		return Values;
	};
	const auto IsTheReadingRow = [](TConstArrayView<FDNA3AssetDetailsRow> Rows)
	{
		return Rows.Num() == 1 && Rows[0].Value.ToString().StartsWith(TEXT("being read"));
	};
	const TArray<FString> Unlocked = TagsOf(*Streamed.Asset);
	TestTrue(TEXT("with no locked image standing the details show the fragment rows"), !IsTheReadingRow(FDNA3AssetDetails::MakeRows(*Streamed.Asset)));
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Held = Image->TryLock();
		TestTrue(TEXT("while the image is locked the details panel shows its one row"), Held.IsValid() && IsTheReadingRow(FDNA3AssetDetails::MakeRows(*Streamed.Asset)));
		const FString Locked = FString::Join(TagsOf(*Streamed.Asset), TEXT(", "));
		TestEqual(TEXT("and the registry tags answer the import data, as with no locked image standing"), Locked, FString::Join(Unlocked, TEXT(", ")));
		// The authored image names no database: the registry keeps no tag of an empty value.
		TestEqual(TEXT("the tags are the authored image's"), Locked, FString(TEXT("0, (absent), 1, streamed test rig, 3, 1")));
	}
	TestTrue(TEXT("behind the locked image's end the details show the fragment rows again"), !IsTheReadingRow(FDNA3AssetDetails::MakeRows(*Streamed.Asset)));
	return true;
}

// A project's conversion saves the legacy asset's conversion beside it and attaches it to the mesh naming it; the
// asset's bytes are those the Content Browser's conversion gives the same legacy DNA.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectConvertsAndAttachesOnDisk,
	"RigLogic5.DNA3.Convert.Project.ConvertsAndAttachesOnDisk",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectConvertsAndAttachesOnDisk::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FConvertProjectFixture Fixture(*this, TEXT("Converts"));
	if (!Fixture.AddLegacyMesh(LegacyPath))
	{
		return false;
	}
	const FDNA3ProjectConversionReport Report = UE::DNA3Converter::ConvertProject(Fixture.Config());
	TestEqual(TEXT("the legacy asset is converted"), Report.Converted.Num(), 1);
	TestTrue(TEXT("and nothing is refused"), Report.Refused.IsEmpty());
	TestTrue(TEXT("the conversion's file stands beside the legacy asset's"), IFileManager::Get().FileExists(*Fixture.Filename(TEXT("Legacy_DNA3"))));
	const UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	UDNA3Asset* Converted = UserData != nullptr ? UserData->DNA3Asset.Get() : nullptr;
	TestTrue(TEXT("the mesh's DNA3 user data names it"), Converted != nullptr && Converted->GetOutermost()->GetName() == Fixture.PackageName(TEXT("Legacy_DNA3")));

	UDNA* Twin = MakeLegacyAsset(*this, LegacyPath, TEXT("ConvertProjectTwin"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform));
	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	UDNA3Asset* OfTheTwin = Twin != nullptr ? FDNA3LegacyDNAConverter().Convert(Twin, *Factory).Asset : nullptr;
	const TArray<uint8> Bytes = ImageBytes(Converted);
	TestTrue(TEXT("its bytes are the Content Browser's conversion of the same legacy DNA"), OfTheTwin != nullptr && Bytes.Num() > 0 && SameBytes(Bytes, ImageBytes(OfTheTwin)));
	Release(OfTheTwin);
	Release(Twin);
	return true;
}

// Run again over what it converted, a project's conversion changes no file: it decides the legacy asset done from
// the registry alone - the conversion's tags, and the mesh's saved package referring to it and to the legacy asset no
// more - and every line it makes is SKIPPED.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectASecondRunChangesNoFile,
	"RigLogic5.DNA3.Convert.Project.ASecondRunChangesNoFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectASecondRunChangesNoFile::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FConvertProjectFixture Fixture(*this, TEXT("SecondRun"));
	if (!Fixture.AddLegacyMesh(LegacyPath))
	{
		return false;
	}
	TestEqual(TEXT("the first run converts the legacy asset"), UE::DNA3Converter::ConvertProject(Fixture.Config()).Converted.Num(), 1);
	const TArray<FString> Before = Fixture.Hashes();
	const FDNA3ProjectConversionReport Second = UE::DNA3Converter::ConvertProject(Fixture.Config());
	TestTrue(TEXT("the second run changes no file"), Before.Num() > 0 && Fixture.Hashes() == Before);
	TestTrue(TEXT("it converts, refuses and warns of nothing"), Second.Converted.IsEmpty() && Second.Refused.IsEmpty() && Second.Warnings.IsEmpty());
	TestTrue(TEXT("its one SKIPPED line is the legacy asset's"), Second.Skipped.Num() == 1 && Second.Skipped[0].StartsWith(Fixture.Legacy->GetPathName() + TEXT(": already converted")));
	TestEqual(TEXT("and of TO EDIT BY HAND it keeps the line every run makes alone"), Second.ToEditByHand.Num(), 1);
	return true;
}

// A refusal changes no file, for each refusal a fixture can raise: a mesh's file read-only with no revision control;
// the conversion's name borne by an object that is no conversion; a package of that name standing on disk holding no
// object of it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectARefusalChangesNoFile,
	"RigLogic5.DNA3.Convert.Project.ARefusalChangesNoFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectARefusalChangesNoFile::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	const auto RefusedChangingNoFile = [this](FConvertProjectFixture& Fixture, const TCHAR* Refusal)
	{
		const TArray<FString> Before = Fixture.Hashes();
		const FDNA3ProjectConversionReport Report = UE::DNA3Converter::ConvertProject(Fixture.Config());
		TestTrue(*FString::Printf(TEXT("%s: the one line is a refusal saying so"), Refusal), Report.Refused.Num() == 1 && Report.Refused[0].Contains(Refusal) && Report.Converted.IsEmpty());
		TestTrue(*FString::Printf(TEXT("%s: no file changed"), Refusal), Before.Num() > 0 && Fixture.Hashes() == Before);
	};
	AddExpectedErrorPlain(TEXT("is read-only; nothing is converted"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("is no conversion of a legacy DNA of it"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("stands on disk and holds no object"), EAutomationExpectedErrorFlags::Contains, 1);
	{
		FConvertProjectFixture Fixture(*this, TEXT("ReadOnlyMesh"));
		if (Fixture.AddLegacyMesh(LegacyPath) && TestTrue(TEXT("the mesh's file is made read-only"), FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Fixture.Filename(TEXT("Mesh")), true)))
		{
			RefusedChangingNoFile(Fixture, TEXT("is read-only; nothing is converted"));
		}
	}
	{
		FConvertProjectFixture Fixture(*this, TEXT("NameBorne"));
		if (Fixture.AddLegacyMesh(LegacyPath))
		{
			UDNA3AssetUserData* Bearer = NewObject<UDNA3AssetUserData>(CreatePackage(*Fixture.PackageName(TEXT("Legacy_DNA3"))), TEXT("Legacy_DNA3"), RF_Public | RF_Standalone);
			if (Fixture.Save(*Bearer))
			{
				RefusedChangingNoFile(Fixture, TEXT("is no conversion of a legacy DNA of it"));
			}
		}
	}
	{
		FConvertProjectFixture Fixture(*this, TEXT("NameOnDisk"));
		if (Fixture.AddLegacyMesh(LegacyPath))
		{
			UDNA3AssetUserData* Other = NewObject<UDNA3AssetUserData>(CreatePackage(*Fixture.PackageName(TEXT("Legacy_DNA3"))), TEXT("Other"), RF_Public | RF_Standalone);
			if (Fixture.Save(*Other))
			{
				RefusedChangingNoFile(Fixture, TEXT("stands on disk and holds no object"));
			}
		}
	}
	return true;
}

// A dry run changes no file and makes, line for line but the verb, the lines the run over a twin fixture makes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectADryRunChangesNoFile,
	"RigLogic5.DNA3.Convert.Project.ADryRunChangesNoFileAndMakesTheRunsLines",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectADryRunChangesNoFile::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FConvertProjectFixture Dry(*this, TEXT("DryRun"));
	FConvertProjectFixture Twin(*this, TEXT("Run"));
	if (!Dry.AddLegacyMesh(LegacyPath) || !Twin.AddLegacyMesh(LegacyPath))
	{
		return false;
	}
	const TArray<FString> Before = Dry.Hashes();
	FDNA3ProjectConversionConfig DryConfig = Dry.Config();
	DryConfig.bDryRun = true;
	const FDNA3ProjectConversionReport DryReport = UE::DNA3Converter::ConvertProject(DryConfig);
	TestTrue(TEXT("the dry run changes no file"), Before.Num() > 0 && Dry.Hashes() == Before);
	TestTrue(TEXT("nor the mesh in memory"), Dry.Mesh->GetAssetUserData<UDNA3AssetUserData>() == nullptr && Dry.Mesh->GetAssetUserData<UDNAAssetUserData>() != nullptr);
	TestFalse(TEXT("and makes no package of the conversion's name"), PackageStands(*Dry.PackageName(TEXT("Legacy_DNA3"))));

	const FDNA3ProjectConversionReport Ran = UE::DNA3Converter::ConvertProject(Twin.Config());
	const auto AsTheRunsLines = [&Dry, &Twin](const TArray<FString>& Lines)
	{
		TArray<FString> Restated;
		for (const FString& Line : Lines)
		{
			Restated.Add(Line.Replace(TEXT("would convert into"), TEXT("converted into")).Replace(*Dry.Root, *Twin.Root));
		}
		return Restated;
	};
	TestTrue(TEXT("its CONVERTED line is the run's but for the verb"), Ran.Converted.Num() == 1 && AsTheRunsLines(DryReport.Converted) == Ran.Converted);
	TestTrue(TEXT("its TO EDIT BY HAND lines are the run's"), AsTheRunsLines(DryReport.ToEditByHand) == Ran.ToEditByHand);
	TestTrue(TEXT("its WARNING, SKIPPED and REFUSED lines are the run's"), AsTheRunsLines(DryReport.Warnings) == Ran.Warnings && AsTheRunsLines(DryReport.Skipped) == Ran.Skipped && AsTheRunsLines(DryReport.Refused) == Ran.Refused);
	return true;
}

// A conversion whose save fails is attached to no mesh: the mesh's file and the mesh in memory are as they were. The
// save is made to fail by a read-only directory standing at the conversion's file name, which no package check sees.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectAMeshIsAttachedOnlyBehindItsSavedAsset,
	"RigLogic5.DNA3.Convert.Project.AMeshIsAttachedOnlyBehindItsSavedAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectAMeshIsAttachedOnlyBehindItsSavedAsset::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FConvertProjectFixture Fixture(*this, TEXT("SaveFails"));
	if (!Fixture.AddLegacyMesh(LegacyPath))
	{
		return false;
	}
	const FString Blocking = Fixture.Filename(TEXT("Legacy_DNA3"));
	if (!TestTrue(TEXT("a read-only directory stands at the conversion's file name"), IFileManager::Get().MakeDirectory(*Blocking, true) && FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Blocking, true)))
	{
		return false;
	}
	const TArray<FString> Before = Fixture.Hashes();
	// The converter's line, and the engine's two of the save it refuses (SavePackageUtilities.cpp, SavePackage2.cpp).
	AddExpectedErrorPlain(TEXT("the save to"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("as it is read only"), EAutomationExpectedErrorFlags::Contains, 0);
	AddExpectedErrorPlain(TEXT("Error saving"), EAutomationExpectedErrorFlags::Contains, 0);
	const FDNA3ProjectConversionReport Report = UE::DNA3Converter::ConvertProject(Fixture.Config());
	TestTrue(TEXT("the one line is the refusal of an asset not saved and attached to no mesh"), Report.Refused.Num() == 1 && Report.Refused[0].Contains(TEXT("not saved, attached to no mesh")) && Report.Converted.IsEmpty());
	TestTrue(TEXT("no file changed, the mesh's included"), Before.Num() > 0 && Fixture.Hashes() == Before);
	TestTrue(TEXT("the mesh in memory carries its legacy user data and no DNA3 user data"), Fixture.Mesh->GetAssetUserData<UDNAAssetUserData>() != nullptr && Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>() == nullptr);
	return true;
}

// Two meshes naming one legacy asset share its one conversion.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectTwoMeshesShareOneAsset,
	"RigLogic5.DNA3.Convert.Project.TwoMeshesShareOneAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectTwoMeshesShareOneAsset::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FConvertProjectFixture Fixture(*this, TEXT("TwoMeshes"));
	USkeletalMesh* Other = Fixture.AddLegacyMesh(LegacyPath) ? Fixture.AddMesh(TEXT("Other"), Fixture.Legacy) : nullptr;
	if (Other == nullptr)
	{
		return false;
	}
	const FDNA3ProjectConversionReport Report = UE::DNA3Converter::ConvertProject(Fixture.Config());
	TestEqual(TEXT("the legacy asset is converted once"), Report.Converted.Num(), 1);
	const UDNA3AssetUserData* First = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	const UDNA3AssetUserData* Second = Other->GetAssetUserData<UDNA3AssetUserData>();
	TestTrue(TEXT("both meshes' DNA3 user data name one asset"), First != nullptr && Second != nullptr && First->DNA3Asset != nullptr && First->DNA3Asset == Second->DNA3Asset);
	TArray<FString> Conversions;
	IFileManager::Get().FindFilesRecursive(Conversions, *Fixture.Directory, *(FString(TEXT("*_DNA3")) + FPackageName::GetAssetPackageExtension()), true, false);
	TestEqual(TEXT("in one file"), Conversions.Num(), 1);
	return true;
}

// A mesh embedding the older legacy DNA is converted under -AllMeshes alone, into <mesh>_DNA3 beside it, which it
// then carries in place of the older user data; without it, no file changes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectAnEmbeddedLegacyDNAConvertsBesideItsMesh,
	"RigLogic5.DNA3.Convert.Project.AnEmbeddedLegacyDNAConvertsBesideItsMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectAnEmbeddedLegacyDNAConvertsBesideItsMesh::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FConvertProjectFixture Fixture(*this, TEXT("Embedded"));
	USkeletalMesh* Mesh = Fixture.NewMesh(TEXT("Embedding"));
	UDNAAsset* Older = NewObject<UDNAAsset>(Mesh);
	if (!TestTrue(TEXT("the older legacy asset user data initializes from the file"), Older->Init(LegacyPath)))
	{
		return false;
	}
	Mesh->AddAssetUserData(Older);
	if (!Fixture.Save(*Mesh))
	{
		return false;
	}
	const TArray<FString> Before = Fixture.Hashes();
	FDNA3ProjectConversionConfig Searched = Fixture.Config();
	const FDNA3ProjectConversionReport Without = UE::DNA3Converter::ConvertProject(Searched);
	TestTrue(TEXT("without -AllMeshes nothing is converted or refused"), Without.Converted.IsEmpty() && Without.Refused.IsEmpty());
	TestTrue(TEXT("and no file changes"), Before.Num() > 0 && Fixture.Hashes() == Before);

	Searched.bAllMeshes = true;
	const FDNA3ProjectConversionReport With = UE::DNA3Converter::ConvertProject(Searched);
	TestEqual(TEXT("under -AllMeshes the mesh's legacy DNA is converted"), With.Converted.Num(), 1);
	const UDNA3AssetUserData* UserData = Mesh->GetAssetUserData<UDNA3AssetUserData>();
	TestTrue(TEXT("into <mesh>_DNA3 beside the mesh, saved, which the mesh carries"), UserData != nullptr && UserData->DNA3Asset != nullptr &&
		UserData->DNA3Asset->GetOutermost()->GetName() == Fixture.PackageName(TEXT("Embedding_DNA3")) && IFileManager::Get().FileExists(*Fixture.Filename(TEXT("Embedding_DNA3"))));
	TestNull(TEXT("in place of the older legacy user data"), Mesh->GetAssetUserData<UDNAAsset>());
	return true;
}

// An anim graph holding the legacy node is named under TO EDIT BY HAND and left as it is, and the mesh whose legacy
// user data leaves while it stands gets the WARNING line.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectAGraphHoldingTheLegacyNodeIsReported,
	"RigLogic5.DNA3.Convert.Project.AGraphHoldingTheLegacyNodeIsReported",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectAGraphHoldingTheLegacyNodeIsReported::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	UClass* LegacyNode = LoadClass<UAnimGraphNode_Base>(nullptr, TEXT("/Script/RigLogicDeveloper.AnimGraphNode_RigLogic"));
	if (LegacyNode == nullptr)
	{
		AddWarning(TEXT("skipped: the legacy RigLogic plugin's graph node does not load; RigLogicDeveloper is not loaded"));
		return true;
	}
	FConvertProjectFixture Fixture(*this, TEXT("Graph"));
	if (!Fixture.AddLegacyMesh(LegacyPath))
	{
		return false;
	}
	USkeleton* Skeleton = NewObject<USkeleton>(CreatePackage(*Fixture.PackageName(TEXT("Skeleton"))), TEXT("Skeleton"), RF_Public | RF_Standalone);
	UAnimBlueprint* Graph = UE::RL5Developer::Tests::MakeBlueprint(*this, Skeleton, LegacyNode);
	if (Graph == nullptr || !Fixture.Save(*Skeleton) ||
		!TestTrue(TEXT("the anim blueprint moves under the fixture's root"), Graph->Rename(TEXT("Graph"), CreatePackage(*Fixture.PackageName(TEXT("Graph"))), REN_DontCreateRedirectors | REN_NonTransactional)) ||
		!Fixture.Save(*Graph))
	{
		return false;
	}
	const FString GraphFile = Fixture.Filename(TEXT("Graph"));
	const FString GraphHash = LexToString(FMD5Hash::HashFile(*GraphFile));
	AddExpectedErrorPlain(TEXT("its legacy user data is removed while"), EAutomationExpectedErrorFlags::Contains, 1);
	const FDNA3ProjectConversionReport Report = UE::DNA3Converter::ConvertProject(Fixture.Config());
	const FString GraphPath = Graph->GetPathName();
	TestTrue(TEXT("TO EDIT BY HAND names the anim blueprint holding the legacy node"), Report.ToEditByHand.ContainsByPredicate([&GraphPath](const FString& Line)
	{
		return Line.StartsWith(GraphPath + TEXT(" (")) && Line.Contains(TEXT("an anim graph holding the legacy RigLogic node"));
	}));
	TestEqual(TEXT("whose file is left as it is"), LexToString(FMD5Hash::HashFile(*GraphFile)), GraphHash);
	TestTrue(TEXT("and the mesh whose legacy user data left gets the WARNING line"), Report.Warnings.Num() == 1 && Report.Warnings[0].Contains(Fixture.Mesh->GetPathName()));
	return true;
}

// By default the legacy user data leaves the mesh, the CONVERTED line says so, and the mesh's saved package refers
// to the conversion and no more to the legacy asset: the removed user data is not saved with it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectTheLegacyUserDataLeavesByDefault,
	"RigLogic5.DNA3.Convert.Project.TheLegacyUserDataLeavesByDefault",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectTheLegacyUserDataLeavesByDefault::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FConvertProjectFixture Fixture(*this, TEXT("Leaves"));
	if (!Fixture.AddLegacyMesh(LegacyPath))
	{
		return false;
	}
	const FDNA3ProjectConversionReport Report = UE::DNA3Converter::ConvertProject(Fixture.Config());
	TestTrue(TEXT("the CONVERTED line says the legacy user data is removed"), Report.Converted.Num() == 1 && Report.Converted[0].EndsWith(TEXT("the legacy user data removed")));
	TestNull(TEXT("the mesh carries no legacy user data"), Fixture.Mesh->GetAssetUserData<UDNAAssetUserData>());
	const TArray<FName> Dependencies = Fixture.DependenciesOf(TEXT("Mesh"));
	TestTrue(TEXT("its saved package refers to the conversion's"), Dependencies.Contains(FName(*Fixture.PackageName(TEXT("Legacy_DNA3")))));
	TestFalse(TEXT("and no more to the legacy asset's"), Dependencies.Contains(FName(*Fixture.PackageName(TEXT("Legacy")))));
	return true;
}

// Under -KeepLegacyUserData the mesh carries both user data, the CONVERTED line says the legacy one is kept, no
// WARNING line is made, and a second run is SKIPPED with no file changed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ProjectKeepLegacyUserDataKeepsIt,
	"RigLogic5.DNA3.Convert.Project.KeepLegacyUserDataKeepsIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ProjectKeepLegacyUserDataKeepsIt::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FConvertProjectFixture Fixture(*this, TEXT("Keeps"));
	if (!Fixture.AddLegacyMesh(LegacyPath))
	{
		return false;
	}
	FDNA3ProjectConversionConfig Searched = Fixture.Config();
	Searched.bKeepLegacyUserData = true;
	const FDNA3ProjectConversionReport First = UE::DNA3Converter::ConvertProject(Searched);
	TestTrue(TEXT("the CONVERTED line says the legacy user data is kept"), First.Converted.Num() == 1 && First.Converted[0].EndsWith(TEXT("the legacy user data kept")));
	TestTrue(TEXT("the mesh carries both user data"), Fixture.Mesh->GetAssetUserData<UDNAAssetUserData>() != nullptr && Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>() != nullptr);
	TestTrue(TEXT("and no WARNING line is made"), First.Warnings.IsEmpty());
	const TArray<FString> Before = Fixture.Hashes();
	const FDNA3ProjectConversionReport Second = UE::DNA3Converter::ConvertProject(Searched);
	TestTrue(TEXT("a second run is SKIPPED"), Second.Converted.IsEmpty() && Second.Refused.IsEmpty() && Second.Skipped.Num() == 1);
	TestTrue(TEXT("and changes no file"), Before.Num() > 0 && Fixture.Hashes() == Before);
	return true;
}

// A legacy asset's per-platform LOD limit converts platform by platform, legacy "Max LOD" into MinLOD ("Minimum
// LOD") and "Min LOD" into MaxLOD ("Maximum LOD"); its -1 and a value past 254 are 255; the commandlet's line names
// what is carried. A legacy asset at its defaults converts into the DNA3 asset's own limit and names none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetTheLegacyLODLimitIsCarriedPlatformByPlatform,
	"RigLogic5.DNA3.Convert.TheLegacyLODLimitIsCarriedPlatformByPlatform",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetTheLegacyLODLimitIsCarriedPlatformByPlatform::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor;
	using namespace UE::DNA3Editor::Tests;

	const FDNA3LegacyLODLimit AtDefaults = UE::DNA3Converter::LODLimitOf(FDNAConfig());
	TestTrue(TEXT("a legacy configuration at its defaults carries a new DNA3 asset's limit"), AtDefaults.MinLOD.Default == GetDefault<UDNA3Asset>()->MinLOD.Default
		&& AtDefaults.MaxLOD.Default == GetDefault<UDNA3Asset>()->MaxLOD.Default && AtDefaults.MinLOD.PerPlatform.IsEmpty() && AtDefaults.MaxLOD.PerPlatform.IsEmpty());
	TestEqual(TEXT("and names none"), UE::DNA3Converter::DescribeCarried(AtDefaults), FString());

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FDNAConfig Config = FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform);
	Config.MaxLODPerPlatform = FPerPlatformInt(1);
	Config.MaxLODPerPlatform.PerPlatform.Add(TEXT("Android"), 2);
	Config.MinLODPerPlatform = FPerPlatformInt(-1);
	Config.MinLODPerPlatform.PerPlatform.Add(TEXT("Android"), 3);
	Config.MinLODPerPlatform.PerPlatform.Add(TEXT("Switch"), 300);
	UDNA* Legacy = MakeLegacyAsset(*this, LegacyPath, TEXT("LegacyLimited"), Config);
	if (Legacy == nullptr)
	{
		return false;
	}
	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	UDNA3Asset* Converted = FDNA3LegacyDNAConverter().Convert(Legacy, *Factory).Asset;
	if (!TestNotNull(TEXT("the legacy asset converts"), Converted))
	{
		Release(Legacy);
		return false;
	}
	TestTrue(TEXT("a carried limit is the asset's own: its switch is on"), Converted->bOverrideLODLimit);
	TestEqual(TEXT("legacy Max LOD is the Minimum LOD"), Converted->MinLOD.Default, 1);
	TestTrue(TEXT("platform by platform"), Converted->MinLOD.PerPlatform.Num() == 1 && Converted->MinLOD.PerPlatform.FindRef(TEXT("Android")) == 2);
	TestEqual(TEXT("legacy Min LOD -1 is the last LOD"), Converted->MaxLOD.Default, 255);
	TestTrue(TEXT("legacy Min LOD by platform, 300 the last LOD"), Converted->MaxLOD.PerPlatform.Num() == 2
		&& Converted->MaxLOD.PerPlatform.FindRef(TEXT("Android")) == 3 && Converted->MaxLOD.PerPlatform.FindRef(TEXT("Switch")) == 255);
	TestEqual(TEXT("the commandlet's line names what is carried"), UE::DNA3Converter::DescribeCarried(UE::DNA3Converter::LODLimitOf(Legacy->DNAConfig)),
		FString(TEXT("Minimum LOD 1, Android 2, Maximum LOD 255, Android 3, Switch 255")));
	Release(Converted);
	Release(Legacy);
	return true;
}

// A legacy asset's ExactLODs are not carried: its conversion warns once and holds the limit its Max and Min LOD name.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetLegacyExactLODsAreWarnedOfNotCarried,
	"RigLogic5.DNA3.Convert.LegacyExactLODsAreWarnedOfNotCarried",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetLegacyExactLODsAreWarnedOfNotCarried::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor;
	using namespace UE::DNA3Editor::Tests;

	FString LegacyPath;
	FString TwinPath;
	if (!FirstSuiteLegacyPair(*this, LegacyPath, TwinPath))
	{
		return true;
	}
	FDNAConfig Config = FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform);
	Config.ExactLODs = {0, 2};
	UDNA* Legacy = MakeLegacyAsset(*this, LegacyPath, TEXT("LegacyExact"), Config);
	if (Legacy == nullptr)
	{
		return false;
	}
	AddExpectedError(TEXT("its legacy ExactLODs are not carried"), EAutomationExpectedErrorFlags::Contains, 1);
	UDNA3AssetFactory* Factory = NewObject<UDNA3AssetFactory>(GetTransientPackage());
	UDNA3Asset* Converted = FDNA3LegacyDNAConverter().Convert(Legacy, *Factory).Asset;
	if (!TestNotNull(TEXT("the legacy asset converts"), Converted))
	{
		Release(Legacy);
		return false;
	}
	TestTrue(TEXT("the limit is the one Max and Min LOD name"), Converted->MinLOD.Default == 0 && Converted->MaxLOD.Default == 255
		&& Converted->MinLOD.PerPlatform.IsEmpty() && Converted->MaxLOD.PerPlatform.IsEmpty());
	TestFalse(TEXT("a limit at the legacy defaults leaves the switch off: the project's limit applies"), Converted->bOverrideLODLimit);
	Release(Converted);
	Release(Legacy);
	return true;
}

namespace UE::DNA3Editor::Tests
{
	// The Warning lines said through it; nothing passed on.
	class FHeardWarnings : public FFeedbackContext
	{
	public:
		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if ((Verbosity & ELogVerbosity::VerbosityMask) == ELogVerbosity::Warning)
			{
				Lines.Emplace(V);
			}
		}

		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category, double Time) override
		{
			Serialize(V, Verbosity, Category);
		}

		TArray<FString> Lines;
	};
}

// A legacy conversion's report naming the ML joint module's absent convention keys is said at import as exactly one
// Warning, which names them; its twin, the same report of a file with every convention key, says no Warning. Pinned
// where the import takes the converter's report: no fixture authors a legacy ML joint module.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAbsentMLConventionKeysAreOneWarning,
	"RigLogic5.DNA3.Convert.AConversionReportNamingAbsentMLConventionKeysIsOneWarningNamingThem",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAbsentMLConventionKeysAreOneWarning::RunTest(const FString& Parameters)
{
	using UE::DNA3Editor::Tests::FHeardWarnings;

	pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const char Rewritten[] = "rbf solver 0: re-expressed as a twist";
	const char KeysAbsent[] = "mlJoints: the ML joint module omits convention keys (JointRotationSignAxisX, JointRotationSequence); the legacy "
		"evaluator reads such a module in the rig's own convention, which every TransformScatter op takes";
	dna3tools::Report WithKeysAbsent{MemRes};
	WithKeysAbsent.add(dna3tools::Report::Code::RBFSolverReexpressedAsTwist, av::ConstArrayView<char>{Rewritten, sizeof(Rewritten) - 1u});
	WithKeysAbsent.add(dna3tools::Report::Code::MLJointsConventionKeysAbsent, av::ConstArrayView<char>{KeysAbsent, sizeof(KeysAbsent) - 1u});
	dna3tools::Report WithEveryKey{MemRes};
	WithEveryKey.add(dna3tools::Report::Code::RBFSolverReexpressedAsTwist, av::ConstArrayView<char>{Rewritten, sizeof(Rewritten) - 1u});

	FDNA3ImportSource OfKeysAbsent;
	OfKeysAbsent.Filename = TEXT("authored");
	FHeardWarnings SaidOfKeysAbsent;
	UE::DNA3Converter::LogConversionReport(OfKeysAbsent, WithKeysAbsent, &SaidOfKeysAbsent);
	TestTrue(*FString::Printf(TEXT("absent keys: exactly one Warning, naming them (%s)"), *FString::Join(SaidOfKeysAbsent.Lines, TEXT(" | "))),
		SaidOfKeysAbsent.Lines.Num() == 1 && SaidOfKeysAbsent.Lines[0].Contains(TEXT("MLJointsConventionKeysAbsent"))
		&& SaidOfKeysAbsent.Lines[0].Contains(TEXT("JointRotationSignAxisX, JointRotationSequence")));

	FDNA3ImportSource OfEveryKey;
	OfEveryKey.Filename = TEXT("authored");
	FHeardWarnings SaidOfEveryKey;
	UE::DNA3Converter::LogConversionReport(OfEveryKey, WithEveryKey, &SaidOfEveryKey);
	TestEqual(TEXT("every key present: no Warning"), SaidOfEveryKey.Lines.Num(), 0);
	return true;
}

// A legacy conversion's report naming the ML joint module's absent type keys and its absent convention keys is said at
// import as one Warning for each kind, in the report's order, each naming its keys and how the import reads them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAbsentMLKeysAreOneWarningForEachKind,
	"RigLogic5.DNA3.Convert.AConversionReportNamingAbsentMLTypeAndConventionKeysIsOneWarningForEachKind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAbsentMLKeysAreOneWarningForEachKind::RunTest(const FString& Parameters)
{
	using UE::DNA3Editor::Tests::FHeardWarnings;

	pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const char TypeKeysAbsent[] = "mlJoints: the import keeps 4 paired entries, laid out at 9 attributes per joint, without the type key(s) "
		"JointRotationType (read as EulerAngles), the evaluator's reading of an absent key";
	const char ConventionKeysAbsent[] = "mlJoints: the ML joint module omits convention keys (JointRotationSequence); the legacy evaluator "
		"reads such a module in the rig's own convention, which every TransformScatter op takes";
	dna3tools::Report Report{MemRes};
	Report.add(dna3tools::Report::Code::MLJointsTypeKeysAbsent, av::ConstArrayView<char>{TypeKeysAbsent, sizeof(TypeKeysAbsent) - 1u});
	Report.add(dna3tools::Report::Code::MLJointsConventionKeysAbsent, av::ConstArrayView<char>{ConventionKeysAbsent, sizeof(ConventionKeysAbsent) - 1u});

	FDNA3ImportSource Source;
	Source.Filename = TEXT("authored");
	FHeardWarnings Said;
	UE::DNA3Converter::LogConversionReport(Source, Report, &Said);
	return TestTrue(*FString::Printf(TEXT("one Warning for each kind, each naming its keys and their reading (%s)"), *FString::Join(Said.Lines, TEXT(" | "))),
		Said.Lines.Num() == 2
		&& Said.Lines[0].Contains(TEXT("MLJointsTypeKeysAbsent")) && Said.Lines[0].Contains(TEXT("JointRotationType (read as EulerAngles)"))
		&& Said.Lines[1].Contains(TEXT("MLJointsConventionKeysAbsent")) && Said.Lines[1].Contains(TEXT("JointRotationSequence"))
		&& Said.Lines[1].Contains(TEXT("in the rig's own convention")));
}

// An editor's save of a mesh's DNA3 user data writes its tagged properties alone, byte for byte what the base class's
// serialization writes, and declares no custom version beyond the base's: also behind a cook's PreSave that prepared a
// record a cook's save of it writes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAnEditorSaveOfAMeshsUserDataIsItsTaggedPropertiesAlone,
	"RigLogic5.DNA3.Asset.AnEditorSaveOfAMeshsUserDataIsItsTaggedPropertiesAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAnEditorSaveOfAMeshsUserDataIsItsTaggedPropertiesAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	if (!TestNotNull(TEXT("the mesh's DNA3 user data"), UserData))
	{
		return false;
	}
	TArray<uint8> Cooked;
	const bool bCooked = CookSave(*UserData, Cooked);
	const TOptional<TSharedPtr<const TArray<uint8>>> Carried = CookedMeshDataLoadedFrom(Cooked, Fixture.Mesh.Get());
	TestTrue(TEXT("a cook's save behind its PreSave writes a record"), bCooked && Carried.IsSet() && Carried.GetValue().IsValid());
	TArray<uint8> Saved;
	FMemoryWriter SavedWriter(Saved, true);
	FObjectAndNameAsStringProxyArchive SavedArchive(SavedWriter, false);
	UserData->Serialize(SavedArchive);
	TArray<uint8> Tagged;
	FMemoryWriter TaggedWriter(Tagged, true);
	FObjectAndNameAsStringProxyArchive TaggedArchive(TaggedWriter, false);
	UserData->UAssetUserData::Serialize(TaggedArchive);
	return TestTrue(TEXT("the editor's save is the base class's bytes, with its custom versions"), !Saved.IsEmpty() && Saved == Tagged && !SavedArchive.IsError()
		&& SavedWriter.GetCustomVersions().GetAllVersions().Num() == TaggedWriter.GetCustomVersions().GetAllVersions().Num());
}

#endif
