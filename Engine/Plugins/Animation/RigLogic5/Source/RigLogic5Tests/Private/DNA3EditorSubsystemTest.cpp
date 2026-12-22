// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "DNA3Asset.h"
#include "DNA3AssetFactory.h"
#include "DNA3AssetImportData.h"
#include "DNA3AssetUserData.h"
#include "DNA3ConversionTestFixture.h"
#include "DNA3EditorSubsystem.h"
#include "DNA3EditorTestSupport.h"
#include "DNA3Image.h"
#include "DNA3ImageTestSeam.h"
#include "DNA3ImportOptions.h"
#include "DNA3ImportSteps.h"
#include "DNA3ImportReport.h"
#include "DNA3ScriptResult.h"
#include "DNAAssetUserData.h"
#include "RL5AuthoredRig.h"
#include "RL5Residency.h"
#include "RL5ResidencyStats.h"
#include "RL5ScriptResult.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Async/Async.h"
#include "ContentBrowserDataSubsystem.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformFileManager.h"
#include "IAssetTools.h"
#include "IContentBrowserDataModule.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/NamePermissionList.h"
#include "Misc/OutputDevice.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Types.h>
#include <pma/ScopedPtr.h>

namespace UE::DNA3Editor::ScriptTests
{
	using namespace UE::DNA3Editor::TestSupport;
	using namespace UE::RL5Module::Tests;
	using UE::DNA3Editor::Tests::FConvertProjectFixture;

	// The owner name the tests' permission list entries are registered under and removed by.
	constexpr const TCHAR* PermissionOwner = TEXT("RigLogic5Tests.Script");

	enum class EAuthored : uint8
	{
		// AuthorRig's rig: every gate passes.
		Sound,
		// Two fragments of one asset declaring four LODs and two: DescriptorMismatch, an Error of the semantic walk alone.
		TwoLODCounts,
		// Every joint under one name: findings of the semantic walk for each joint after the first.
		OneJointName,
		// Sound's asset 1 beside an asset 2 of TwoLODCounts' two fragments: DescriptorMismatch in asset 2 alone.
		SoundBesideTwoLODCounts,
		// Sound's rig with its delta block's first row tagged JointAttribute::Invalid: a tag the load and structural gates
		// never judge and the coordinate system conversion refuses (InvalidDeltaRow) ahead of its first write.
		UnknownDeltaRowTag,
	};

	// The canonical image of the authored rig; empty, with the error, where a step refuses.
	static TArray<uint8> AuthorBytes(FAutomationTestBase& Test, EAuthored Authored)
	{
		auto DNA = pma::makeScoped<dna3::DNA>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		FAuthoredRig Rigs[3];
		auto Fragment = AuthorRigFragment(Rigs[0], 1u, 0u, Authored == EAuthored::TwoLODCounts ? 4u : 1u, 0u, TEXT(""));
		if (Authored == EAuthored::OneJointName)
		{
			auto Joints = Fragment->joints(0u);
			for (n2io::LengthType Slot = 0; Slot < Joints.ids().length(); ++Slot)
			{
				SetText(Joints.names()[Slot], TEXT("joint"));
			}
		}
		if (Authored == EAuthored::UnknownDeltaRowTag)
		{
			Fragment->deltaBlocks(0u).blocks()[0].attributes()[0] = dna3::JointAttribute::Invalid;
		}
		bool bAttached = static_cast<bool>(DNA->attach(std::move(Fragment)));
		if (Authored == EAuthored::TwoLODCounts)
		{
			bAttached = bAttached && DNA->attach(AuthorRigFragment(Rigs[1], 1u, 1u, 2u, 1u, TEXT("short_")));
		}
		if (Authored == EAuthored::SoundBesideTwoLODCounts)
		{
			bAttached = bAttached && DNA->attach(AuthorRigFragment(Rigs[1], 2u, 0u, 4u, 0u, TEXT("other_"))) && DNA->attach(AuthorRigFragment(Rigs[2], 2u, 1u, 2u, 1u, TEXT("short_")));
		}
		if (!bAttached)
		{
			Test.AddError(TEXT("an authored fragment does not attach"));
			return TArray<uint8>();
		}
		return CanonicalBytes(Test, *DNA);
	}

	// A DNA3 asset holding Bytes as an import makes them, in a package of its own in the content folder Folder, left
	// clean; null, with the error, where a gate refuses them. Neither is transient: MarkPackageDirty skips an object
	// transient along its outer chain, and a dirty flag left clean over a transient one pins nothing.
	static UDNA3Asset* StoreAsset(FAutomationTestBase& Test, const FString& Folder, const TCHAR* Name, TArray<uint8> Bytes)
	{
		const TSharedPtr<FDNA3Image> Image = ImportImage(Test, MoveTemp(Bytes));
		UPackage* Package = CreatePackage(*(Folder / Name));
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(Package, FName(Name), RF_Public | RF_Standalone | RF_Transactional);
		if (!Image.IsValid() || !Asset->Import(Image.ToSharedRef()))
		{
			Test.AddError(FString::Printf(TEXT("%s does not take the authored image"), Name));
			Release(Asset);
			return nullptr;
		}
		Package->SetDirtyFlag(false);
		return Asset;
	}

	// A DNA3 asset streaming Bytes, Name in a package of its own in Folder; null, with the error, where it is not made. A
	// whole image hands out any number of locked images: the lock that refuses another holder is a streamed image's.
	static UDNA3Asset* StreamedAsset(FAutomationTestBase& Test, const FString& Folder, const TCHAR* Name, const TArray<uint8>& Bytes)
	{
		const TSharedPtr<FDNA3Image> Whole = ImportImage(Test, TArray<uint8>(Bytes));
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = Whole.IsValid() ? MakeHeldAsset(Whole.ToSharedRef(), Bytes, Held, n2io::PersistentId(), CreatePackage(*(Folder / Name)), FName(Name)) : nullptr;
		if (Asset == nullptr || !Asset->GetImage()->IsStreamed())
		{
			Test.AddError(FString::Printf(TEXT("%s does not stream the authored image"), Name));
			Release(Asset);
			return nullptr;
		}
		return Asset;
	}

	static UDNA3ImportOptions* AuthoredOptions()
	{
		UDNA3ImportOptions* Options = NewObject<UDNA3ImportOptions>(GetTransientPackage());
		Options->CoordinateSystem = AuthoredSystem();
		return Options;
	}

	static UDNA3EditorSubsystem* Subsystem(FAutomationTestBase& Test)
	{
		UDNA3EditorSubsystem* Found = GEditor != nullptr ? GEditor->GetEditorSubsystem<UDNA3EditorSubsystem>() : nullptr;
		Test.TestNotNull(TEXT("the editor subsystem"), Found);
		return Found;
	}

	// What a refusal must leave of an asset: its image's bytes and its package's dirty flag.
	struct FAssetState
	{
		explicit FAssetState(const UDNA3Asset* Asset)
			: Bytes(ImageBytes(Asset))
			, bDirty(Asset->GetPackage()->IsDirty())
		{
		}

		bool operator==(const FAssetState& Other) const
		{
			return bDirty == Other.bDirty && SameBytes(Bytes, Other.Bytes);
		}

		TArray<uint8> Bytes;
		bool bDirty;
	};

	// The report members a script reads, equal member for member.
	static bool SameReports(const FDNA3ImportReport& A, const FDNA3ImportReport& B)
	{
		if (A.Refusal != B.Refusal || A.Verdict != B.Verdict || A.NumErrors != B.NumErrors || A.NumWarnings != B.NumWarnings || A.FirstError != B.FirstError
			|| A.Issues.Num() != B.Issues.Num() || A.bIssuesTruncated != B.bIssuesTruncated || A.IssueStats.Num() != B.IssueStats.Num())
		{
			return false;
		}
		for (int32 Index = 0; Index < A.Issues.Num(); ++Index)
		{
			const FDNA3Issue& X = A.Issues[Index];
			const FDNA3Issue& Y = B.Issues[Index];
			if (X.Severity != Y.Severity || X.Code != Y.Code || X.CodeNumber != Y.CodeNumber || X.FragmentId != Y.FragmentId || X.LOD != Y.LOD || X.Unit != Y.Unit
				|| X.Field != Y.Field || X.ObjectOrdinal != Y.ObjectOrdinal || X.Index != Y.Index || X.Message != Y.Message)
			{
				return false;
			}
		}
		return true;
	}

	// Removes the tests' entries from the permission lists however a test ends.
	struct FScopedPermissionEntries
	{
		~FScopedPermissionEntries()
		{
			IAssetTools& AssetTools = IAssetTools::Get();
			AssetTools.GetFolderPermissionList()->UnregisterOwner(FName(PermissionOwner));
			AssetTools.GetWritableFolderPermissionList()->UnregisterOwner(FName(PermissionOwner));
			AssetTools.GetAssetClassPathPermissionList(EAssetClassAction::ExportAsset)->UnregisterOwner(FName(PermissionOwner));
		}
	};

	static FString VirtualPathOf(const FString& InternalPath)
	{
		UContentBrowserDataSubsystem* ContentBrowserData = IContentBrowserDataModule::Get().GetSubsystem();
		if (ContentBrowserData == nullptr)
		{
			return InternalPath;
		}
		TStringBuilder<256> Virtual;
		ContentBrowserData->ConvertInternalPathToVirtual(InternalPath, Virtual);
		return FString(Virtual.ToView());
	}

	// A skeletal mesh in a package of its own under /Temp/RigLogic5Tests/Meshes, neither transient, left clean.
	static USkeletalMesh* MakeMesh(const TCHAR* Name)
	{
		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/RigLogic5Tests/Meshes/%s"), Name));
		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(Package, FName(Name), RF_Public | RF_Standalone | RF_Transactional);
		Package->SetDirtyFlag(false);
		return Mesh;
	}

	// The assets the DNA3 user data entries of Mesh name, in order.
	static TArray<const UDNA3Asset*> AttachedEntries(const USkeletalMesh& Mesh)
	{
		TArray<const UDNA3Asset*> Named;
		for (const UAssetUserData* UserData : *Mesh.GetAssetUserDataArray())
		{
			if (const UDNA3AssetUserData* Of = Cast<UDNA3AssetUserData>(UserData))
			{
				Named.Add(Of->DNA3Asset);
			}
		}
		return Named;
	}

	static FString ExportPath(const TCHAR* Name)
	{
		return FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("RigLogic5Tests"), Name);
	}
}

// validate_file reports what FDNA3Image::Import reports of the same bytes at the same tiers: a sound file Ok, a file the
// semantic walk refuses ValidationRefused with its findings, three bytes the load gates' refusal, an absent file
// FileNotRead, a max_num_issues below 1 InvalidArgument.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptValidateFileReportsWhatTheImportOfTheSameBytesReports,
	"RigLogic5.DNA3.Script.ValidateFileReportsWhatTheImportOfTheSameBytesReports",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptValidateFileReportsWhatTheImportOfTheSameBytesReports::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	const TArray<uint8> Sound = AuthorBytes(*this, EAuthored::Sound);
	const TArray<uint8> Refused = AuthorBytes(*this, EAuthored::TwoLODCounts);
	const TArray<uint8> ThreeBytes = {0x44, 0x4E, 0x41};
	const FScopedFile SoundFile(*this, TEXT("ScriptValidateSound.dna3"), Sound);
	const FScopedFile RefusedFile(*this, TEXT("ScriptValidateRefused.dna3"), Refused);
	const FScopedFile ShortFile(*this, TEXT("ScriptValidateShort.dna3"), ThreeBytes);
	if (Script == nullptr || SoundFile.Path.IsEmpty() || RefusedFile.Path.IsEmpty() || ShortFile.Path.IsEmpty())
	{
		return false;
	}

	const FDNA3ScriptResult Ok = Script->ValidateFile(SoundFile.Path, {}, 1000);
	TestTrue(TEXT("a sound file is Ok, with no finding"), Ok.Status == EDNA3ScriptStatus::Ok && Ok.Report.NumErrors == 0 && Ok.Report.Refusal == EDNA3ImportRefusal::None);
	TestTrue(TEXT("its report is the import's of the same bytes"), SameReports(Ok.Report, FDNA3Image::Import(TArray<uint8>(Sound)).Report));

	const FDNA3ScriptResult Semantic = Script->ValidateFile(RefusedFile.Path, {}, 1000);
	TestTrue(TEXT("a file the semantic walk refuses is ValidationRefused at that gate, with its errors"),
		Semantic.Status == EDNA3ScriptStatus::ValidationRefused && Semantic.Report.Refusal == EDNA3ImportRefusal::Semantic && Semantic.Report.NumErrors > 0 && Semantic.Report.Issues.Num() > 0);
	TestTrue(TEXT("its report is the import's of the same bytes, finding for finding"), SameReports(Semantic.Report, FDNA3Image::Import(TArray<uint8>(Refused)).Report));
	const FDNA3ScriptResult StructuralOnly = Script->ValidateFile(RefusedFile.Path, {EDNA3ValidationTier::Structural}, 1000);
	TestTrue(TEXT("the same file under the structural tiers alone is Ok: the tiers asked are the tiers run"),
		StructuralOnly.Status == EDNA3ScriptStatus::Ok && SameReports(StructuralOnly.Report, FDNA3Image::Import(TArray<uint8>(Refused), dna3::ValidationTier::Structural, false).Report));

	const FDNA3ScriptResult Load = Script->ValidateFile(ShortFile.Path, {}, 1000);
	TestTrue(TEXT("three bytes are refused by the load gates, the library's word in the verdict"),
		Load.Status == EDNA3ScriptStatus::ValidationRefused && Load.Report.Refusal == EDNA3ImportRefusal::Load && !Load.Report.Verdict.IsEmpty()
		&& SameReports(Load.Report, FDNA3Image::Import(TArray<uint8>(ThreeBytes)).Report));

	// The engine's file read warns of the absent file once.
	AddExpectedErrorPlain(TEXT("Failed to read file"), EAutomationExpectedErrorFlags::Contains, 1);
	TestEqual(TEXT("an absent file is FileNotRead"), Script->ValidateFile(ExportPath(TEXT("ScriptValidateAbsent.dna3")), {}, 1000).Status, EDNA3ScriptStatus::FileNotRead);
	TestEqual(TEXT("max_num_issues 0 is InvalidArgument"), Script->ValidateFile(SoundFile.Path, {}, 0).Status, EDNA3ScriptStatus::InvalidArgument);
	return true;
}

// An import asking every tier but the structural ones, with the semantic walk, runs every tier, the walk adding those:
// its image is fully validated.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImportTheTiersTheSemanticWalkCompletesFullyValidateTheImage,
	"RigLogic5.DNA3.Import.AnImportWhoseSemanticWalkAddsTheStructuralTiersItLeavesOutFullyValidatesTheImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImportTheTiersTheSemanticWalkCompletesFullyValidateTheImage::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	TArray<uint8> Sound = AuthorBytes(*this, EAuthored::Sound);
	if (Sound.IsEmpty())
	{
		return false;
	}
	const FDNA3ImportedImage Imported = FDNA3Image::Import(MoveTemp(Sound), dna3::ValidationTier::Hash | dna3::ValidationTier::OrdinalCounters | dna3::ValidationTier::Padding, true);
	TestTrue(TEXT("the image is made and fully validated"), Imported.Image.IsValid() && Imported.Image->TryLock()->IsFullyValidated());
	return true;
}

// validate_asset runs the tiers asked over the asset's image and nothing else: the structural tiers over an image the
// semantic walk refuses are Ok, the import's tiers refuse it with the findings validate_file reports of its bytes; a
// null asset, no image, a held lock and an asset mid-load are refused by their statuses; no refusal changes the asset's
// bytes or its package's dirty flag.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptValidateAssetRunsTheTiersAskedAndNoOther,
	"RigLogic5.DNA3.Script.ValidateAssetRunsTheTiersAskedAndNoOther",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptValidateAssetRunsTheTiersAskedAndNoOther::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	const TArray<uint8> Refused = AuthorBytes(*this, EAuthored::TwoLODCounts);
	const FScopedFile RefusedFile(*this, TEXT("ScriptValidateAsset.dna3"), Refused);
	// The refused image handed out as a package saved before the import's gate would hand it out.
	UDNA3Asset* Asset = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Validate"), TEXT("ScriptValidateAsset"), AuthorBytes(*this, EAuthored::Sound));
	const TSharedPtr<FDNA3Image> RefusedImage = FDNA3ImageTestSeam::Load(TArray<uint8>(Refused)).Image;
	if (Asset != nullptr && RefusedImage.IsValid())
	{
		FDNA3AssetTestSeam::HandOut(*Asset, RefusedImage.ToSharedRef());
	}
	UDNA3Asset* Streamed = StreamedAsset(*this, TEXT("/Temp/RigLogic5Tests/Validate"), TEXT("ScriptValidateStreamed"), AuthorBytes(*this, EAuthored::Sound));
	if (Script == nullptr || Asset == nullptr || !RefusedImage.IsValid() || Streamed == nullptr || RefusedFile.Path.IsEmpty())
	{
		Release(Asset);
		Release(Streamed);
		return false;
	}
	const FAssetState Before(Asset);

	TestEqual(TEXT("the structural tiers over an image only the semantic walk refuses are Ok"), Script->ValidateAsset(Asset, {EDNA3ValidationTier::Structural}, 1000).Status, EDNA3ScriptStatus::Ok);
	const FDNA3ScriptResult Whole = Script->ValidateAsset(Asset, {}, 1000);
	TestTrue(TEXT("the import's tiers refuse it at the semantic gate"), Whole.Status == EDNA3ScriptStatus::ValidationRefused && Whole.Report.Refusal == EDNA3ImportRefusal::Semantic);
	TestTrue(TEXT("with the findings validate_file reports of its bytes"), SameReports(Whole.Report, Script->ValidateFile(RefusedFile.Path, {}, 1000).Report));
	const FDNA3ScriptResult SemanticAlone = Script->ValidateAsset(Asset, {EDNA3ValidationTier::Semantic}, 1000);
	TestTrue(TEXT("Semantic alone runs behind the structural tiers, added and said"), SemanticAlone.Status == EDNA3ScriptStatus::ValidationRefused && SemanticAlone.Message.Contains(TEXT("Structural")));

	TestEqual(TEXT("a null asset is InvalidArgument"), Script->ValidateAsset(nullptr, {}, 1000).Status, EDNA3ScriptStatus::InvalidArgument);
	{
		const TSharedPtr<FDNA3Image> Image = Streamed->GetImage();
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Held = Image->TryLock();
		TestTrue(TEXT("premise: the test holds the streamed image's lock"), Held.IsValid() && Image->IsLocked());
		TestEqual(TEXT("an image another holder has locked is ImageLocked"), Script->ValidateAsset(Streamed, {}, 1000).Status, EDNA3ScriptStatus::ImageLocked);
	}
	Asset->SetFlags(RF_NeedPostLoad);
	TestEqual(TEXT("an asset still needing its PostLoad is AssetNotLoaded"), Script->ValidateAsset(Asset, {}, 1000).Status, EDNA3ScriptStatus::AssetNotLoaded);
	Asset->ClearFlags(RF_NeedPostLoad);
	UDNA3Asset* Empty = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestEqual(TEXT("an asset with no image is NoImage"), Script->ValidateAsset(Empty, {}, 1000).Status, EDNA3ScriptStatus::NoImage);
	TestEqual(TEXT("max_num_issues 0 is InvalidArgument"), Script->ValidateAsset(Asset, {}, 0).Status, EDNA3ScriptStatus::InvalidArgument);
	TestTrue(TEXT("no call changed the asset's bytes or its package's dirty flag"), FAssetState(Asset) == Before);
	Release(Empty);
	Release(Streamed);
	Release(Asset);
	return true;
}

// The tier enum's 0 entry is None, hidden, and selects no tier: a list naming it is InvalidArgument for validate_file
// and validate_asset, beside a tier or alone, and the asset is left as it was; an empty list still runs an import's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptValidationTierNoneSelectsNoTier,
	"RigLogic5.DNA3.Script.ValidationTierNoneSelectsNoTier",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptValidationTierNoneSelectsNoTier::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	const UEnum* Enum = StaticEnum<EDNA3ValidationTier>();
	const int32 ZeroIndex = Enum->GetIndexByValue(0);
	TestTrue(TEXT("the enum's 0 entry is None, hidden"), ZeroIndex != INDEX_NONE && Enum->GetNameStringByIndex(ZeroIndex) == TEXT("None") && Enum->HasMetaData(TEXT("Hidden"), ZeroIndex));
	TestTrue(TEXT("a default EDNA3ValidationTier is None"), EDNA3ValidationTier() == EDNA3ValidationTier::None);

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	const TArray<uint8> Sound = AuthorBytes(*this, EAuthored::Sound);
	const FScopedFile SoundFile(*this, TEXT("ScriptValidateTierNone.dna3"), Sound);
	UDNA3Asset* Asset = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Validate"), TEXT("ScriptValidateTierNone"), Sound);
	if (Script == nullptr || Asset == nullptr || SoundFile.Path.IsEmpty())
	{
		return false;
	}
	const FAssetState Before(Asset);

	TestEqual(TEXT("validate_file with None alone is InvalidArgument"), Script->ValidateFile(SoundFile.Path, {EDNA3ValidationTier::None}, 1000).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("validate_file with None beside a tier is InvalidArgument"), Script->ValidateFile(SoundFile.Path, {EDNA3ValidationTier::Header, EDNA3ValidationTier::None}, 1000).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("validate_asset with None alone is InvalidArgument"), Script->ValidateAsset(Asset, {EDNA3ValidationTier::None}, 1000).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("validate_asset with None beside Semantic is InvalidArgument"), Script->ValidateAsset(Asset, {EDNA3ValidationTier::Semantic, EDNA3ValidationTier::None}, 1000).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("an empty list still runs an import's tiers over the sound file: Ok"), Script->ValidateFile(SoundFile.Path, {}, 1000).Status, EDNA3ScriptStatus::Ok);
	TestTrue(TEXT("no call changed the asset's bytes or its package's dirty flag"), FAssetState(Asset) == Before);
	Release(Asset);
	return true;
}

// max_num_issues keeps that many findings, errors first, and says so by bIssuesTruncated, while the numbers stay whole;
// above 100000 it is held there and the message says so.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptValidateAssetKeepsMaxNumIssuesAndTheWholeNumbers,
	"RigLogic5.DNA3.Script.ValidateAssetKeepsMaxNumIssuesAndTheWholeNumbers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptValidateAssetKeepsMaxNumIssuesAndTheWholeNumbers::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	UDNA3Asset* Asset = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Truncated"), TEXT("ScriptValidateTruncated"), AuthorBytes(*this, EAuthored::OneJointName));
	if (Script == nullptr || Asset == nullptr)
	{
		return false;
	}
	const FDNA3ScriptResult All = Script->ValidateAsset(Asset, {}, 1000);
	if (All.Report.NumErrors + All.Report.NumWarnings < 2)
	{
		AddWarning(TEXT("skipped in part: the authored image with one joint name holds fewer than two findings"));
		Release(Asset);
		return true;
	}
	const FDNA3ScriptResult One = Script->ValidateAsset(Asset, {}, 1);
	TestTrue(TEXT("one finding is kept and the report says it is truncated"), One.Report.Issues.Num() == 1 && One.Report.bIssuesTruncated);
	TestTrue(TEXT("the numbers are whole"), One.Report.NumErrors == All.Report.NumErrors && One.Report.NumWarnings == All.Report.NumWarnings);
	TestTrue(TEXT("the kept finding is the first of the whole report"), All.Report.Issues.Num() > 0 && One.Report.Issues[0].Message == All.Report.Issues[0].Message && One.Report.Issues[0].Code == All.Report.Issues[0].Code);
	TestFalse(TEXT("the whole report is not truncated"), All.Report.bIssuesTruncated);
	const FDNA3ScriptResult Held = Script->ValidateAsset(Asset, {}, 1000000);
	TestTrue(TEXT("a max_num_issues above 100000 is held there and said"), Held.Message.Contains(TEXT("100000")) && Held.Report.Issues.Num() == All.Report.Issues.Num());
	Release(Asset);
	return true;
}

// import_file stores the bytes the factory's import of the same file under the same options stores, completes its
// result once, with an empty error and the asset first, and leaves the package dirty.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptImportFileStoresWhatTheFactorysImportStores,
	"RigLogic5.DNA3.Script.ImportFileStoresWhatTheFactorysImportStores",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptImportFileStoresWhatTheFactorysImportStores::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	const FScopedFile File(*this, TEXT("ScriptImport.dna3"), AuthorBytes(*this, EAuthored::Sound));
	if (Script == nullptr || File.Path.IsEmpty())
	{
		return false;
	}
	UDNA3ImportOptions* Options = AuthoredOptions();
	UDNA3Asset* Twin = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("the factory imports the file"), UDNA3AssetFactory::ImportFile(File.Path, *Options, Twin)))
	{
		return false;
	}
	const FConvertProjectFixture Destination(*this, TEXT("ScriptImport"));
	const TStrongObjectPtr<UDNA3AsyncResult> Pending(Script->ImportFile(File.Path, Destination.Root.LeftChop(1), TEXT("ScriptImport"), Options));
	UDNA3Asset* Asset = Pending->Value.Assets.Num() == 1 ? Cast<UDNA3Asset>(Pending->Value.Assets[0]) : nullptr;
	TestTrue(TEXT("the result is complete at return, Ok, with an empty error"), Pending->bIsComplete && Pending->Error.IsEmpty() && Pending->Value.Status == EDNA3ScriptStatus::Ok);
	if (!TestNotNull(TEXT("the one asset made is the result's first"), Asset))
	{
		Release(Twin);
		return false;
	}
	TestEqual(TEXT("at the destination"), Asset->GetPathName(), Destination.PackageName(TEXT("ScriptImport.ScriptImport")));
	TestTrue(TEXT("holding the bytes the factory's import holds"), SameBytes(ImageBytes(Asset), ImageBytes(Twin)));
	TestTrue(TEXT("the report is the asset's image as stored: nothing refused"), Pending->Value.Report.Refusal == EDNA3ImportRefusal::None);
	TestTrue(TEXT("the package is left dirty, unsaved"), Asset->GetPackage()->IsDirty());
	// The engine logs the refused second completion.
	AddExpectedErrorPlain(TEXT("more than once"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("the result is completed once: a second completion is refused"), Pending->SetError(TEXT("again")));
	Release(Twin);
	Release(Asset);
	return true;
}

// Every refusal of import_file completes the result with an error whose first word is its status, keeps the report on
// the result, and leaves the destination as it was: no object where there was none, an asset there with its bytes and
// its package's dirty flag. Of a file of two assets, an Error in one refuses that one's import alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptImportFileRefusalsLeaveTheDestinationAsItWas,
	"RigLogic5.DNA3.Script.ImportFileRefusalsLeaveTheDestinationAsItWas",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptImportFileRefusalsLeaveTheDestinationAsItWas::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	const FScopedFile Sound(*this, TEXT("ScriptImportSound.dna3"), AuthorBytes(*this, EAuthored::Sound));
	const FScopedFile Refused(*this, TEXT("ScriptImportRefused.dna3"), AuthorBytes(*this, EAuthored::TwoLODCounts));
	const FScopedFile Mixed(*this, TEXT("ScriptImportMixed.dna3"), AuthorBytes(*this, EAuthored::SoundBesideTwoLODCounts));
	const FConvertProjectFixture Destination(*this, TEXT("ScriptRefusals"));
	const FString Folder = Destination.Root.LeftChop(1);
	UDNA3Asset* Standing = StoreAsset(*this, Folder, TEXT("ScriptImportStanding"), AuthorBytes(*this, EAuthored::OneJointName));
	UDNA3Asset* Locked = StreamedAsset(*this, Folder, TEXT("ScriptImportLocked"), AuthorBytes(*this, EAuthored::Sound));
	if (Script == nullptr || Sound.Path.IsEmpty() || Refused.Path.IsEmpty() || Mixed.Path.IsEmpty() || Standing == nullptr || Locked == nullptr)
	{
		return false;
	}
	// The factory's refusal lines name the file; whether each logs is the factory's, so they are ignored, never required.
	// The fixture's tag holds no "ScriptImport": its error of a directory left behind is not ignored with them.
	AddExpectedError(TEXT("ScriptImport"), EAutomationExpectedErrorFlags::Contains, -1);
	const FScopedPermissionEntries Entries;
	UDNA3ImportOptions* Options = AuthoredOptions();

	const auto Refuses = [this, Script, &Folder](const TCHAR* What, const FString& Filename, const FString& Name, const UDNA3ImportOptions* With, EDNA3ScriptStatus Expected)
	{
		const TStrongObjectPtr<UDNA3AsyncResult> Pending(Script->ImportFile(Filename, Folder, Name, With));
		const FString Leading = StaticEnum<EDNA3ScriptStatus>()->GetNameStringByValue(static_cast<int64>(Expected));
		TestTrue(FString::Printf(TEXT("%s: %s, the error led by the status name"), What, *Leading),
			Pending->bIsComplete && Pending->Value.Status == Expected && Pending->Error.StartsWith(Leading));
		return Pending->Value;
	};

	Refuses(TEXT("an absent file"), ExportPath(TEXT("ScriptImportAbsent.dna3")), TEXT("ScriptImportAbsent"), Options, EDNA3ScriptStatus::FileNotRead);
	TestFalse(TEXT("leaving no package"), PackageStands(*Destination.PackageName(TEXT("ScriptImportAbsent"))));
	const FDNA3ScriptResult Validation = Refuses(TEXT("a file the semantic walk refuses"), Refused.Path, TEXT("ScriptImportRefused"), Options, EDNA3ScriptStatus::ValidationRefused);
	TestTrue(TEXT("its report stays on the result, with its errors"), Validation.Report.Refusal == EDNA3ImportRefusal::Semantic && Validation.Report.NumErrors > 0);
	TestFalse(TEXT("leaving no object"), HoldsAnObject(*Destination.PackageName(TEXT("ScriptImportRefused")), TEXT("ScriptImportRefused")));
	UDNA3ImportOptions* TakingTheSound = AuthoredOptions();
	TakingTheSound->AssetId = 1;
	const TStrongObjectPtr<UDNA3AsyncResult> Taken(Script->ImportFile(Mixed.Path, Folder, TEXT("ScriptImportMixedSound"), TakingTheSound));
	UDNA3Asset* TakenAsset = Taken->Value.Assets.Num() == 1 ? Cast<UDNA3Asset>(Taken->Value.Assets[0]) : nullptr;
	TestTrue(TEXT("of a file of a sound asset and one the semantic walk refuses, the sound one taken is Ok, its report passed"),
		Taken->bIsComplete && Taken->Value.Status == EDNA3ScriptStatus::Ok && Taken->Value.Report.Refusal == EDNA3ImportRefusal::None);
	TestTrue(TEXT("and its asset's image fully validated"), TakenAsset != nullptr && TakenAsset->GetImage().IsValid() && TakenAsset->GetImage()->TryLock()->IsFullyValidated());
	UDNA3ImportOptions* TakingTheRefused = AuthoredOptions();
	TakingTheRefused->AssetId = 2;
	const FDNA3ScriptResult AssetRefused = Refuses(TEXT("the one the semantic walk refuses taken"), Mixed.Path, TEXT("ScriptImportMixedRefused"), TakingTheRefused, EDNA3ScriptStatus::ValidationRefused);
	TestTrue(TEXT("its report is that asset's image as stored, with its errors, and its message names the asset"), AssetRefused.Report.Refusal == EDNA3ImportRefusal::Semantic && AssetRefused.Report.NumErrors > 0
		&& AssetRefused.Message.Contains(TEXT(": asset 2: the image as stored failed the semantic validation: "), ESearchCase::CaseSensitive));
	TestFalse(TEXT("leaving no object"), HoldsAnObject(*Destination.PackageName(TEXT("ScriptImportMixedRefused")), TEXT("ScriptImportMixedRefused")));
	UDNA3ImportOptions* Absent = AuthoredOptions();
	Absent->AssetId = 99;
	Refuses(TEXT("options naming no asset of the file"), Sound.Path, TEXT("ScriptImportNothing"), Absent, EDNA3ScriptStatus::NothingSelected);
	Refuses(TEXT("an empty asset name"), Sound.Path, TEXT(""), Options, EDNA3ScriptStatus::InvalidArgument);
	const TStrongObjectPtr<UDNA3AsyncResult> UnderTemp(Script->ImportFile(Sound.Path, TEXT("/Temp/RigLogic5Tests/Refusals"), TEXT("ScriptImportTemp"), Options));
	TestTrue(TEXT("a destination under the read-only root /Temp/: InvalidArgument, the engine's reason said"), UnderTemp->bIsComplete && UnderTemp->Value.Status == EDNA3ScriptStatus::InvalidArgument
		&& UnderTemp->Error.StartsWith(TEXT("InvalidArgument: /Temp/RigLogic5Tests/Refusals/ScriptImportTemp names no asset a package can hold: ")) && !PackageStands(TEXT("/Temp/RigLogic5Tests/Refusals/ScriptImportTemp")));

	UPackage* Held = CreatePackage(*Destination.PackageName(TEXT("ScriptImportHeld")));
	Held->SetFlags(RF_Transient);
	UObject* Other = NewObject<UDNA3ImportOptions>(Held, TEXT("ScriptImportHeld"), RF_Transient);
	Refuses(TEXT("a destination holding an object of another class"), Sound.Path, TEXT("ScriptImportHeld"), Options, EDNA3ScriptStatus::DestinationHeldByAnother);

	const FAssetState Before(Standing);
	{
		const TSharedPtr<FDNA3Image> Image = Locked->GetImage();
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Holder = Image->TryLock();
		TestTrue(TEXT("premise: the test holds the streamed image's lock"), Holder.IsValid() && Image->IsLocked());
		Refuses(TEXT("over an asset whose image is locked"), Sound.Path, TEXT("ScriptImportLocked"), Options, EDNA3ScriptStatus::ImageLocked);
		TestTrue(TEXT("leaving the locked asset its image"), Locked->GetImage() == Image);
	}
	Refuses(TEXT("over an asset, a file the semantic walk refuses"), Refused.Path, TEXT("ScriptImportStanding"), Options, EDNA3ScriptStatus::ValidationRefused);
	IAssetTools::Get().GetWritableFolderPermissionList()->AddDenyListItem(FName(PermissionOwner), FStringView(Folder));
	Refuses(TEXT("a destination outside the writable folders"), Sound.Path, TEXT("ScriptImportStanding"), Options, EDNA3ScriptStatus::NotPermitted);
	TestTrue(TEXT("no refusal changed the standing asset's bytes or its package's dirty flag"), FAssetState(Standing) == Before);
	Release(TakenAsset);
	Release(Other);
	Release(Locked);
	Release(Standing);
	return true;
}

// Of a defective asset import_file converts: the conversion refusing its data is CoordinateSystemRefused, the report
// naming the conversion and the message the conversion's line; one it converts, the semantic walk refuses as stored, ValidationRefused
// with that report. Neither leaves an object where there was none or changes an asset there.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptImportFileOfADefectiveAssetUnderAConversionStoresNothing,
	"RigLogic5.DNA3.Script.ImportFileOfADefectiveAssetUnderAConversionStoresNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptImportFileOfADefectiveAssetUnderAConversionStoresNothing::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	const FScopedFile UnknownTag(*this, TEXT("ScriptImportUnknownRowTag.dna3"), AuthorBytes(*this, EAuthored::UnknownDeltaRowTag));
	const FScopedFile Refused(*this, TEXT("ScriptImportConvertedRefused.dna3"), AuthorBytes(*this, EAuthored::TwoLODCounts));
	const FConvertProjectFixture Destination(*this, TEXT("ScriptConverted"));
	const FString Folder = Destination.Root.LeftChop(1);
	UDNA3Asset* Standing = StoreAsset(*this, Folder, TEXT("ScriptImportConvertedStanding"), AuthorBytes(*this, EAuthored::Sound));
	if (Script == nullptr || UnknownTag.Path.IsEmpty() || Refused.Path.IsEmpty() || Standing == nullptr)
	{
		Release(Standing);
		return false;
	}
	AddExpectedError(TEXT("ScriptImport"), EAutomationExpectedErrorFlags::Contains, -1);
	UDNA3ImportOptions* Mirrored = AuthoredOptions();
	Mirrored->CoordinateSystem.XAxis = EDNA3AxisDirection::Left;

	const TStrongObjectPtr<UDNA3AsyncResult> Converting(Script->ImportFile(UnknownTag.Path, Folder, TEXT("ScriptImportUnknownRowTag"), Mirrored));
	TestTrue(TEXT("the conversion refusing the asset's data: CoordinateSystemRefused, the error led by it, the report naming the conversion and its verdict, the message the conversion's line"),
		Converting->bIsComplete && Converting->Value.Status == EDNA3ScriptStatus::CoordinateSystemRefused && Converting->Error.StartsWith(TEXT("CoordinateSystemRefused"))
		&& Converting->Value.Report.Refusal == EDNA3ImportRefusal::CoordinateSystem && Converting->Value.Report.Verdict == TEXT("InvalidDeltaRow")
		&& Converting->Value.Report.NumErrors == 0 && Converting->Value.Message.Contains(TEXT("the coordinate system conversion refused the image: InvalidDeltaRow"), ESearchCase::CaseSensitive));
	TestFalse(TEXT("leaving no object"), HoldsAnObject(*Destination.PackageName(TEXT("ScriptImportUnknownRowTag")), TEXT("ScriptImportUnknownRowTag")));
	const TStrongObjectPtr<UDNA3AsyncResult> AsStored(Script->ImportFile(Refused.Path, Folder, TEXT("ScriptImportConvertedRefused"), Mirrored));
	TestTrue(TEXT("an asset converted and refused by the semantic walk as stored: ValidationRefused, its report and line the image as stored"),
		AsStored->bIsComplete && AsStored->Value.Status == EDNA3ScriptStatus::ValidationRefused && AsStored->Value.Report.Refusal == EDNA3ImportRefusal::Semantic
		&& AsStored->Value.Report.NumErrors > 0 && AsStored->Value.Message.Contains(TEXT("the image as stored failed the semantic validation: "), ESearchCase::CaseSensitive));
	TestFalse(TEXT("leaving no object"), HoldsAnObject(*Destination.PackageName(TEXT("ScriptImportConvertedRefused")), TEXT("ScriptImportConvertedRefused")));

	const FAssetState Before(Standing);
	const TStrongObjectPtr<UDNA3AsyncResult> OverConverting(Script->ImportFile(UnknownTag.Path, Folder, TEXT("ScriptImportConvertedStanding"), Mirrored));
	const TStrongObjectPtr<UDNA3AsyncResult> OverAsStored(Script->ImportFile(Refused.Path, Folder, TEXT("ScriptImportConvertedStanding"), Mirrored));
	TestTrue(TEXT("over an asset, the two refusals are those statuses"), OverConverting->Value.Status == EDNA3ScriptStatus::CoordinateSystemRefused && OverAsStored->Value.Status == EDNA3ScriptStatus::ValidationRefused);
	TestTrue(TEXT("and change neither its bytes nor its package's dirty flag"), FAssetState(Standing) == Before);
	Release(Standing);
	return true;
}

// get_metadata is the asset's import data and its image: each member against those, the image hash equal for twins and
// different for another image, and NoImage for an asset holding none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptGetMetadataIsTheImportDataAndTheImage,
	"RigLogic5.DNA3.Script.GetMetadataIsTheImportDataAndTheImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptGetMetadataIsTheImportDataAndTheImage::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	const FScopedFile File(*this, TEXT("ScriptMetadata.dna3"), AuthorBytes(*this, EAuthored::Sound));
	if (Script == nullptr || File.Path.IsEmpty())
	{
		return false;
	}
	UDNA3ImportOptions* Options = AuthoredOptions();
	const FConvertProjectFixture Destination(*this, TEXT("ScriptMetadata"));
	const TStrongObjectPtr<UDNA3AsyncResult> First(Script->ImportFile(File.Path, Destination.Root.LeftChop(1), TEXT("ScriptMetadataFirst"), Options));
	const TStrongObjectPtr<UDNA3AsyncResult> Second(Script->ImportFile(File.Path, Destination.Root.LeftChop(1), TEXT("ScriptMetadataSecond"), Options));
	UDNA3Asset* Asset = First->Value.Assets.Num() == 1 ? Cast<UDNA3Asset>(First->Value.Assets[0]) : nullptr;
	UDNA3Asset* Twin = Second->Value.Assets.Num() == 1 ? Cast<UDNA3Asset>(Second->Value.Assets[0]) : nullptr;
	if (!TestNotNull(TEXT("the file imports twice"), Asset) || !TestTrue(TEXT("the file imports twice"), Twin != nullptr && Asset->AssetImportData != nullptr))
	{
		return false;
	}
	const FDNA3AssetMetadata Metadata = Script->GetMetadata(Asset);
	const UDNA3AssetImportData& Recorded = *Asset->AssetImportData;
	TestEqual(TEXT("Ok"), Metadata.Result.Status, EDNA3ScriptStatus::Ok);
	TestTrue(TEXT("the import data's ids, names and numbers"), Metadata.DatabaseId == Recorded.DatabaseId && Metadata.AssetId == Recorded.AssetId && Metadata.DatabaseName == Recorded.DatabaseName
		&& Metadata.AssetName == Recorded.AssetName && Metadata.NumLODs == static_cast<int32>(Recorded.NumLODs) && Metadata.NumFragments == static_cast<int32>(Recorded.NumFragments)
		&& Metadata.FragmentIds.Num() == Recorded.FragmentIds.Num() && Metadata.SourceFilename == Recorded.GetFirstFilename());
	const TArray<uint8> Bytes = ImageBytes(Asset);
	TestTrue(TEXT("a whole image's number of bytes and its SHA-1"), !Metadata.bStreamed && Metadata.NumImageBytes == Bytes.Num()
		&& Metadata.ImageHash == FSHA1::HashBuffer(Bytes.GetData(), static_cast<uint64>(Bytes.Num())).ToString());
	TestTrue(TEXT("its resident units"), Metadata.NumResidentUnits > 0 && Metadata.NumResidentBytes > 0);
	TestEqual(TEXT("twins have one image hash"), Script->GetMetadata(Twin).ImageHash, Metadata.ImageHash);
	UDNA3Asset* Other = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Metadata"), TEXT("ScriptMetadataOther"), AuthorBytes(*this, EAuthored::OneJointName));
	TestTrue(TEXT("another image has another hash"), Other != nullptr && Script->GetMetadata(Other).ImageHash != Metadata.ImageHash);
	UDNA3Asset* Empty = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestEqual(TEXT("an asset with no image is NoImage"), Script->GetMetadata(Empty).Result.Status, EDNA3ScriptStatus::NoImage);
	TestEqual(TEXT("a null asset is InvalidArgument"), Script->GetMetadata(nullptr).Result.Status, EDNA3ScriptStatus::InvalidArgument);
	Release(Empty);
	Release(Other);
	Release(Twin);
	Release(Asset);
	return true;
}

// export_image writes the image's bytes as they stand, and import_file of the file written stores the same bytes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptExportImageWritesTheBytesAnImportReadsBack,
	"RigLogic5.DNA3.Script.ExportImageWritesTheBytesAnImportReadsBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptExportImageWritesTheBytesAnImportReadsBack::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	UDNA3Asset* Asset = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Export"), TEXT("ScriptExport"), AuthorBytes(*this, EAuthored::Sound));
	if (Script == nullptr || Asset == nullptr)
	{
		return false;
	}
	const FString Path = ExportPath(TEXT("ScriptExport.dna3"));
	IFileManager::Get().Delete(*Path);
	const FAssetState Before(Asset);
	TestEqual(TEXT("the export is Ok"), Script->ExportImage(Asset, Path).Status, EDNA3ScriptStatus::Ok);
	TArray<uint8> Written;
	TestTrue(TEXT("the file holds the image's bytes"), FFileHelper::LoadFileToArray(Written, *Path) && SameBytes(Written, Before.Bytes));
	TestTrue(TEXT("the export changed nothing of the asset"), FAssetState(Asset) == Before);
	const FConvertProjectFixture Destination(*this, TEXT("ScriptExportBack"));
	const TStrongObjectPtr<UDNA3AsyncResult> Back(Script->ImportFile(Path, Destination.Root.LeftChop(1), TEXT("ScriptExportBack"), AuthoredOptions()));
	UDNA3Asset* Imported = Back->Value.Assets.Num() == 1 ? Cast<UDNA3Asset>(Back->Value.Assets[0]) : nullptr;
	TestTrue(TEXT("the file imports back into the same bytes"), Imported != nullptr && SameBytes(ImageBytes(Imported), Before.Bytes));
	TestEqual(TEXT("an existing writable file is replaced"), Script->ExportImage(Asset, Path).Status, EDNA3ScriptStatus::Ok);
	IFileManager::Get().Delete(*Path);
	Release(Imported);
	Release(Asset);
	return true;
}

// Every refusal of export_image writes no file and changes no file standing there: an empty name, an asset with no
// image or a locked one, a read-only file, a class the export permission list refuses.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptExportImageRefusalsWriteNoFile,
	"RigLogic5.DNA3.Script.ExportImageRefusalsWriteNoFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptExportImageRefusalsWriteNoFile::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	UDNA3Asset* Asset = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/ExportRefusals"), TEXT("ScriptExportRefused"), AuthorBytes(*this, EAuthored::Sound));
	UDNA3Asset* Streamed = StreamedAsset(*this, TEXT("/Temp/RigLogic5Tests/ExportRefusals"), TEXT("ScriptExportLocked"), AuthorBytes(*this, EAuthored::Sound));
	if (Script == nullptr || Asset == nullptr || Streamed == nullptr)
	{
		Release(Asset);
		Release(Streamed);
		return false;
	}
	const FScopedPermissionEntries Entries;
	const FString Path = ExportPath(TEXT("ScriptExportRefused.dna3"));
	IFileManager::Get().Delete(*Path);
	const FAssetState Before(Asset);

	TestEqual(TEXT("an empty file name is InvalidArgument"), Script->ExportImage(Asset, FString()).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("a null asset is InvalidArgument"), Script->ExportImage(nullptr, Path).Status, EDNA3ScriptStatus::InvalidArgument);
	UDNA3Asset* Empty = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestEqual(TEXT("an asset with no image is NoImage"), Script->ExportImage(Empty, Path).Status, EDNA3ScriptStatus::NoImage);
	{
		const TSharedPtr<FDNA3Image> Image = Streamed->GetImage();
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Image->TryLock();
		TestTrue(TEXT("premise: the test holds the streamed image's lock"), Locked.IsValid() && Image->IsLocked());
		TestEqual(TEXT("a locked image is ImageLocked"), Script->ExportImage(Streamed, Path).Status, EDNA3ScriptStatus::ImageLocked);
	}
	IAssetTools::Get().GetAssetClassPathPermissionList(EAssetClassAction::ExportAsset)->AddDenyListItem(FName(PermissionOwner), FStringView(UDNA3Asset::StaticClass()->GetClassPathName().ToString()));
	TestEqual(TEXT("a class the export permission list refuses is NotPermitted"), Script->ExportImage(Asset, Path).Status, EDNA3ScriptStatus::NotPermitted);
	IAssetTools::Get().GetAssetClassPathPermissionList(EAssetClassAction::ExportAsset)->UnregisterOwner(FName(PermissionOwner));
	TestFalse(TEXT("no refusal so far wrote the file"), IFileManager::Get().FileExists(*Path));

	const TArray<uint8> Standing = {1, 2, 3};
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	if (TestTrue(TEXT("a file to stand there writes"), FFileHelper::SaveArrayToFile(Standing, *Path)) && TestTrue(TEXT("and is made read-only"), PlatformFile.SetReadOnly(*Path, true)))
	{
		TestEqual(TEXT("a read-only file is NotPermitted"), Script->ExportImage(Asset, Path).Status, EDNA3ScriptStatus::NotPermitted);
		TArray<uint8> Kept;
		TestTrue(TEXT("and keeps its bytes"), FFileHelper::LoadFileToArray(Kept, *Path) && SameBytes(Kept, Standing));
		PlatformFile.SetReadOnly(*Path, false);
	}
	IFileManager::Get().Delete(*Path);
	TestTrue(TEXT("no refusal changed the asset's bytes or its package's dirty flag"), FAssetState(Asset) == Before);
	Release(Empty);
	Release(Streamed);
	Release(Asset);
	return true;
}

// The residency stats a script reads are the runtime's own: get_residency_stats is UE::RL5Module::GetResidencyStats
// with the path virtual, and NoResidency where none stands; list_residency_stats holds the record of each residency,
// and a.RigLogic5.ListResidencies prints its line from the record ListResidencies hands out.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptResidencyStatsAreTheRuntimesWithVirtualPaths,
	"RigLogic5.DNA3.Script.ResidencyStatsAreTheRuntimesWithVirtualPaths",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptResidencyStatsAreTheRuntimesWithVirtualPaths::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	UDNA3Asset* Asset = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Stats"), TEXT("ScriptStats"), AuthorBytes(*this, EAuthored::Sound));
	if (Script == nullptr || !TestNotNull(TEXT("the shared rigs"), Rigs) || Asset == nullptr)
	{
		return false;
	}
	const FRL5ResidencyStatsResult NoneStands = Script->GetResidencyStats(Asset);
	TestEqual(TEXT("an asset with no residency is NoResidency"), NoneStands.Result.Status, EDNA3ScriptStatus::NoResidency);
	TestTrue(TEXT("and has no stats"), NoneStands.Stats.AssetPath.IsEmpty() && NoneStands.Stats.NumRigLODs == 0 && NoneStands.Stats.FirstResidentRigLOD == INDEX_NONE);
	TestFalse(TEXT("and the call made none"), UE::RL5Module::GetResidencyStats(*Asset).IsSet());
	const FRL5ResidencyStatsResult NoAsset = Script->GetResidencyStats(nullptr);
	TestTrue(TEXT("a null asset is InvalidArgument and has none"), NoAsset.Result.Status == EDNA3ScriptStatus::InvalidArgument && NoAsset.Stats.AssetPath.IsEmpty());

	if (!TestTrue(TEXT("the asset's residency"), Rigs->GetResidency(*Asset).IsValid()))
	{
		Release(Asset);
		return false;
	}
	const TOptional<FRL5ResidencyStats> Runtime = UE::RL5Module::GetResidencyStats(*Asset);
	const FRL5ResidencyStatsResult Read = Script->GetResidencyStats(Asset);
	const FRL5ResidencyStats& Stats = Read.Stats;
	if (!TestTrue(TEXT("the stats of the asset with a residency, Ok"), Read.Result.Status == EDNA3ScriptStatus::Ok && Runtime.IsSet()))
	{
		Release(Asset);
		return false;
	}
	TestTrue(TEXT("the runtime's record, member for member"), Runtime->AssetPath == Asset->GetPathName() && Stats.ResidencyPolicy == Runtime->ResidencyPolicy
		&& Stats.EvictionPolicy == Runtime->EvictionPolicy && Stats.Representation == Runtime->Representation && Stats.MinMeshLODInUse == Runtime->MinMeshLODInUse
		&& Stats.FirstResidentRigLOD == Runtime->FirstResidentRigLOD && Stats.NumRigLODs == Runtime->NumRigLODs && Stats.bTaskInFlight == Runtime->bTaskInFlight
		&& Stats.bFetchInFlight == Runtime->bFetchInFlight && !Stats.bPendingRelease);
	TestEqual(TEXT("its path virtual"), Stats.AssetPath, VirtualPathOf(Asset->GetPathName()));

	const FRL5ResidencyListResult ListedResult = Script->ListResidencyStats();
	TestEqual(TEXT("the list is Ok"), ListedResult.Result.Status, EDNA3ScriptStatus::Ok);
	const TArray<FRL5ResidencyStats>& Listed = ListedResult.Residencies;
	TestEqual(TEXT("the list holds the asset's record once"), Listed.FilterByPredicate([&Stats](const FRL5ResidencyStats& Each) { return Each.AssetPath == Stats.AssetPath; }).Num(), 1);
	const TArray<FRL5ResidencyStats> Walked = Rigs->ListResidencies();
	TestEqual(TEXT("one record a residency the walk finds"), Listed.Num(), Walked.Num());
	const FRL5ResidencyStats* Record = Walked.FindByPredicate([Asset](const FRL5ResidencyStats& Each) { return Each.AssetPath == Asset->GetPathName(); });
	FPrintedLines Printed;
	IConsoleManager::Get().ProcessUserConsoleInput(TEXT("a.RigLogic5.ListResidencies"), Printed, nullptr);
	TestTrue(TEXT("the command prints the asset's line from the record"), Record != nullptr && FString::Join(Printed.Lines, TEXT("\n")).Contains(FString::Printf(TEXT("%s: policy %s, eviction %s, representation %s, finest LOD in use none"),
		*Record->AssetPath, *StaticEnum<EDNA3ResidencyPolicy>()->GetNameStringByValue(static_cast<int64>(Record->ResidencyPolicy)),
		*StaticEnum<EDNA3EvictionPolicy>()->GetNameStringByValue(static_cast<int64>(Record->EvictionPolicy)),
		*StaticEnum<ERL5UnitRepresentation>()->GetNameStringByValue(static_cast<int64>(Record->Representation)))));

	const FScopedPermissionEntries Entries;
	IAssetTools::Get().GetFolderPermissionList()->AddDenyListItem(FName(PermissionOwner), FStringView(TEXT("/Temp/RigLogic5Tests/Stats")));
	const FRL5ResidencyStatsResult Outside = Script->GetResidencyStats(Asset);
	TestTrue(TEXT("an asset outside the permitted folders is NotPermitted and has no stats a script reads"), Outside.Result.Status == EDNA3ScriptStatus::NotPermitted && Outside.Stats.AssetPath.IsEmpty());
	TestEqual(TEXT("and is not listed"), Script->ListResidencyStats().Residencies.Num(), Listed.Num() - 1);
	Release(Asset);
	return true;
}

// Off the game thread every call does nothing and asserts nothing: a reporting call answers NotOnGameThread, an
// awaitable call makes no object and returns null; a refusal completes UDNA3AsyncResult and URL5EvaluationResult on a
// worker alike.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptEveryCallOffTheGameThreadAnswersItsStatus,
	"RigLogic5.DNA3.Script.EveryCallOffTheGameThreadAnswersItsStatus",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptEveryCallOffTheGameThreadAnswersItsStatus::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	const FScopedFile File(*this, TEXT("ScriptOffThread.dna3"), AuthorBytes(*this, EAuthored::Sound));
	UDNA3Asset* Asset = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/OffThread"), TEXT("ScriptOffThread"), AuthorBytes(*this, EAuthored::Sound));
	// A destination import_file takes on the game thread: off it, the thread alone refuses.
	const FConvertProjectFixture Destination(*this, TEXT("ScriptOffThread"));
	const FString Folder = Destination.Root.LeftChop(1);
	const TStrongObjectPtr<UDNA3AsyncResult> Imported(NewObject<UDNA3AsyncResult>());
	const TStrongObjectPtr<URL5EvaluationResult> Evaluated(NewObject<URL5EvaluationResult>());
	if (Script == nullptr || File.Path.IsEmpty() || Asset == nullptr)
	{
		return false;
	}
	const FString Path = ExportPath(TEXT("ScriptOffThreadExport.dna3"));
	IFileManager::Get().Delete(*Path);
	const FAssetState Before(Asset);

	bool bOffThread = false;
	EDNA3ScriptStatus Validated = EDNA3ScriptStatus::Ok;
	EDNA3ScriptStatus ValidatedAsset = EDNA3ScriptStatus::Ok;
	bool bImportMadeAnObject = true;
	EDNA3ScriptStatus Metadata = EDNA3ScriptStatus::Ok;
	EDNA3ScriptStatus Exported = EDNA3ScriptStatus::Ok;
	EDNA3ScriptStatus StatsRead = EDNA3ScriptStatus::Ok;
	bool bStats = true;
	EDNA3ScriptStatus ListRead = EDNA3ScriptStatus::Ok;
	int32 NumListed = -1;
	USkeletalMesh* Mesh = MakeMesh(TEXT("ScriptOffThreadMesh"));
	EDNA3ScriptStatus Attached = EDNA3ScriptStatus::Ok;
	EDNA3ScriptStatus Detached = EDNA3ScriptStatus::Ok;
	EDNA3ScriptStatus FoundAttached = EDNA3ScriptStatus::Ok;
	bool bFoundAttached = true;
	Async(EAsyncExecution::Thread, [&]()
	{
		bOffThread = !IsInGameThread();
		Validated = Script->ValidateFile(File.Path, {}, 1000).Status;
		ValidatedAsset = Script->ValidateAsset(Asset, {}, 1000).Status;
		bImportMadeAnObject = Script->ImportFile(File.Path, Folder, TEXT("ScriptOffThreadImport"), nullptr) != nullptr;
		Metadata = Script->GetMetadata(Asset).Result.Status;
		Exported = Script->ExportImage(Asset, Path).Status;
		const FRL5ResidencyStatsResult Stats = Script->GetResidencyStats(Asset);
		StatsRead = Stats.Result.Status;
		bStats = !Stats.Stats.AssetPath.IsEmpty();
		const FRL5ResidencyListResult ListedOffThread = Script->ListResidencyStats();
		ListRead = ListedOffThread.Result.Status;
		NumListed = ListedOffThread.Residencies.Num();
		Attached = Script->AttachToSkeletalMesh(Asset, Mesh).Status;
		Detached = Script->DetachFromSkeletalMesh(Mesh).Status;
		const FDNA3AttachedAssetResult Found = Script->GetAttachedAsset(Mesh);
		FoundAttached = Found.Result.Status;
		bFoundAttached = Found.Asset != nullptr;

		FDNA3ScriptResult Refused;
		Refused.Status = EDNA3ScriptStatus::FileNotRead;
		Imported->Complete(MoveTemp(Refused));
		FRL5EvaluationValue NotEvaluated;
		NotEvaluated.Result.Status = EDNA3ScriptStatus::RigRefused;
		Evaluated->Complete(MoveTemp(NotEvaluated));
	}).Wait();

	TestTrue(TEXT("premise: the calls ran off the game thread"), bOffThread);
	TestEqual(TEXT("validate_file"), Validated, EDNA3ScriptStatus::NotOnGameThread);
	TestEqual(TEXT("validate_asset"), ValidatedAsset, EDNA3ScriptStatus::NotOnGameThread);
	TestFalse(TEXT("import_file makes no object and returns null"), bImportMadeAnObject);
	TestEqual(TEXT("get_metadata"), Metadata, EDNA3ScriptStatus::NotOnGameThread);
	TestEqual(TEXT("export_image"), Exported, EDNA3ScriptStatus::NotOnGameThread);
	TestTrue(TEXT("get_residency_stats and list_residency_stats answer NotOnGameThread with no stats"), StatsRead == EDNA3ScriptStatus::NotOnGameThread && !bStats && ListRead == EDNA3ScriptStatus::NotOnGameThread && NumListed == 0);
	TestTrue(TEXT("attach, detach and get_attached_asset answer NotOnGameThread, get_attached_asset naming no asset"), Attached == EDNA3ScriptStatus::NotOnGameThread && Detached == EDNA3ScriptStatus::NotOnGameThread
		&& FoundAttached == EDNA3ScriptStatus::NotOnGameThread && !bFoundAttached);
	TestTrue(TEXT("the mesh carries no DNA3 user data and its package is clean"), AttachedEntries(*Mesh).IsEmpty() && !Mesh->GetPackage()->IsDirty());
	Release(Mesh);
	TestFalse(TEXT("no package was made and no file written"), PackageStands(*Destination.PackageName(TEXT("ScriptOffThreadImport"))) || IFileManager::Get().FileExists(*Path));
	TestTrue(TEXT("nothing of the asset changed"), FAssetState(Asset) == Before);
	TestEqual(TEXT("an import result refused off the game thread holds the refusal"), Imported->Value.Status, EDNA3ScriptStatus::FileNotRead);
	TestEqual(TEXT("an evaluation result refused off the game thread holds the refusal"), Evaluated->Value.Result.Status, EDNA3ScriptStatus::RigRefused);
	Release(Asset);
	return true;
}

// Every scripted call of UDNA3EditorSubsystem is PythonCallable and none BlueprintCallable.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptEveryCallIsPythonCallableAndNoneBlueprintCallable,
	"RigLogic5.DNA3.Script.EveryCallIsPythonCallableAndNoneBlueprintCallable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptEveryCallIsPythonCallableAndNoneBlueprintCallable::RunTest(const FString& Parameters)
{
	const TCHAR* Calls[] = {TEXT("ValidateFile"), TEXT("ValidateAsset"), TEXT("ImportFile"), TEXT("GetMetadata"), TEXT("ExportImage"), TEXT("GetResidencyStats"), TEXT("ListResidencyStats"),
		TEXT("AttachToSkeletalMesh"), TEXT("DetachFromSkeletalMesh"), TEXT("GetAttachedAsset")};
	for (const TCHAR* Call : Calls)
	{
		TestNotNull(FString::Printf(TEXT("%s is reflected"), Call), UDNA3EditorSubsystem::StaticClass()->FindFunctionByName(Call));
	}
	int32 NumFunctions = 0;
	for (TFieldIterator<UFunction> Function(UDNA3EditorSubsystem::StaticClass(), EFieldIteratorFlags::ExcludeSuper); Function; ++Function)
	{
		++NumFunctions;
		TestTrue(FString::Printf(TEXT("%s is PythonCallable"), *Function->GetName()), Function->HasMetaData(TEXT("PythonCallable")));
		TestFalse(FString::Printf(TEXT("%s is not BlueprintCallable"), *Function->GetName()), Function->HasAnyFunctionFlags(FUNC_BlueprintCallable | FUNC_BlueprintPure));
	}
	TestTrue(TEXT("the class declares the calls"), NumFunctions >= static_cast<int32>(UE_ARRAY_COUNT(Calls)));
	return true;
}

// attach_to_skeletal_mesh puts one DNA3 user data naming the asset on the mesh through the conversion's attach step:
// get_attached_asset names it, a second attach of another asset re-points the one entry, the same step called directly
// leaves a twin mesh as the call leaves it, and the mesh's package is left dirty.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptAttachIsTheConversionsStepAndASecondAttachRepointsTheOne,
	"RigLogic5.DNA3.Script.AttachIsTheConversionsStepAndASecondAttachRepointsTheOne",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptAttachIsTheConversionsStepAndASecondAttachRepointsTheOne::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	UDNA3Asset* First = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Attach"), TEXT("ScriptAttachFirst"), AuthorBytes(*this, EAuthored::Sound));
	UDNA3Asset* Second = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Attach"), TEXT("ScriptAttachSecond"), AuthorBytes(*this, EAuthored::OneJointName));
	USkeletalMesh* Mesh = MakeMesh(TEXT("ScriptAttachMesh"));
	USkeletalMesh* Twin = MakeMesh(TEXT("ScriptAttachTwin"));
	if (Script == nullptr || First == nullptr || Second == nullptr)
	{
		return false;
	}
	const FDNA3AttachedAssetResult NoneCarried = Script->GetAttachedAsset(Mesh);
	TestTrue(TEXT("a mesh carrying no DNA3 user data is Ok and names no asset"), NoneCarried.Result.Status == EDNA3ScriptStatus::Ok && NoneCarried.Asset == nullptr);
	const FDNA3ScriptResult Attached = Script->AttachToSkeletalMesh(First, Mesh);
	TestTrue(TEXT("the attach is Ok and names the mesh it changed"), Attached.Status == EDNA3ScriptStatus::Ok && Attached.Assets.Num() == 1 && Attached.Assets[0] == Mesh);
	const FDNA3AttachedAssetResult Carried = Script->GetAttachedAsset(Mesh);
	TestTrue(TEXT("get_attached_asset is Ok and names the asset"), Carried.Result.Status == EDNA3ScriptStatus::Ok && Carried.Asset == First);
	const FDNA3AttachedAssetResult NoMesh = Script->GetAttachedAsset(nullptr);
	TestTrue(TEXT("a null mesh is InvalidArgument and names no asset"), NoMesh.Result.Status == EDNA3ScriptStatus::InvalidArgument && NoMesh.Asset == nullptr);
	TestTrue(TEXT("the mesh's package is left dirty"), Mesh->GetPackage()->IsDirty());
	Script->AttachToSkeletalMesh(Second, Mesh);
	TestTrue(TEXT("a second attach re-points the one entry"), AttachedEntries(*Mesh) == TArray<const UDNA3Asset*>({Second}));
	UE::DNA3Editor::Private::AttachUserData(*Second, *Twin);
	TestTrue(TEXT("the conversion's step called directly leaves the twin as the call leaves the mesh"), AttachedEntries(*Twin) == AttachedEntries(*Mesh));
	Release(Twin);
	Release(Mesh);
	Release(Second);
	Release(First);
	return true;
}

// detach_from_skeletal_mesh removes the DNA3 user data and leaves the legacy user data; a mesh carrying none is Ok and
// left clean; a null argument and a mesh outside the writable folders are refused, changing neither the mesh's user
// data nor its package's dirty flag.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptDetachLeavesTheLegacyUserDataAndRefusalsChangeNoMesh,
	"RigLogic5.DNA3.Script.DetachLeavesTheLegacyUserDataAndRefusalsChangeNoMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptDetachLeavesTheLegacyUserDataAndRefusalsChangeNoMesh::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptTests;

	UDNA3EditorSubsystem* Script = Subsystem(*this);
	UDNA3Asset* Asset = StoreAsset(*this, TEXT("/Temp/RigLogic5Tests/Detach"), TEXT("ScriptDetach"), AuthorBytes(*this, EAuthored::Sound));
	USkeletalMesh* Mesh = MakeMesh(TEXT("ScriptDetachMesh"));
	if (Script == nullptr || Asset == nullptr)
	{
		return false;
	}
	const FScopedPermissionEntries Entries;
	Mesh->AddAssetUserData(NewObject<UDNAAssetUserData>(Mesh, NAME_None, RF_Transient));
	Script->AttachToSkeletalMesh(Asset, Mesh);
	Mesh->GetPackage()->SetDirtyFlag(false);

	TestEqual(TEXT("a null mesh is InvalidArgument"), Script->DetachFromSkeletalMesh(nullptr).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("a null asset is InvalidArgument"), Script->AttachToSkeletalMesh(nullptr, Mesh).Status, EDNA3ScriptStatus::InvalidArgument);
	IAssetTools::Get().GetWritableFolderPermissionList()->AddDenyListItem(FName(PermissionOwner), FStringView(TEXT("/Temp/RigLogic5Tests/Meshes")));
	TestEqual(TEXT("detach from a mesh outside the writable folders is NotPermitted"), Script->DetachFromSkeletalMesh(Mesh).Status, EDNA3ScriptStatus::NotPermitted);
	TestEqual(TEXT("and attach to it"), Script->AttachToSkeletalMesh(Asset, Mesh).Status, EDNA3ScriptStatus::NotPermitted);
	IAssetTools::Get().GetWritableFolderPermissionList()->UnregisterOwner(FName(PermissionOwner));
	TestTrue(TEXT("no refusal changed the mesh's user data or its package's dirty flag"),
		AttachedEntries(*Mesh) == TArray<const UDNA3Asset*>({Asset}) && Mesh->GetAssetUserData<UDNAAssetUserData>() != nullptr && !Mesh->GetPackage()->IsDirty());

	TestEqual(TEXT("detach is Ok"), Script->DetachFromSkeletalMesh(Mesh).Status, EDNA3ScriptStatus::Ok);
	TestTrue(TEXT("the DNA3 user data is gone, the legacy user data left"), AttachedEntries(*Mesh).IsEmpty() && Mesh->GetAssetUserData<UDNAAssetUserData>() != nullptr);
	TestTrue(TEXT("the package is left dirty"), Mesh->GetPackage()->IsDirty());
	Mesh->GetPackage()->SetDirtyFlag(false);
	const FDNA3ScriptResult Again = Script->DetachFromSkeletalMesh(Mesh);
	TestTrue(TEXT("a mesh carrying none is Ok, names no change and is left clean"), Again.Status == EDNA3ScriptStatus::Ok && Again.Assets.IsEmpty() && !Mesh->GetPackage()->IsDirty());
	Release(Mesh);
	Release(Asset);
	return true;
}

#endif
