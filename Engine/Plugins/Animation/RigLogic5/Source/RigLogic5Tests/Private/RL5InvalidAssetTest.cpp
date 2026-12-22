// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetCustomVersion.h"
#include "DNA3AssetImportData.h"
#include "DNA3Image.h"
#include "DNA3ImportReport.h"
#include "DNA3Module.h"
#include "DNA3VendoredRevisions.h"
#include "RL5AuthoredRig.h"
#include "RL5SharedRig.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Async/Async.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "HAL/PlatformTime.h"
#include "Hash/Blake3.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreMisc.h"
#include "Misc/DataValidation.h"
#include "Serialization/ArchiveSavePackageData.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "UObject/ArchiveCookContext.h"
#include "UObject/Class.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/UObjectGlobals.h"

#include <dna3/Types.h>
#include <riglogic5/types/Status.h>

namespace UE::RL5Module::InvalidAssetTests
{
	using namespace UE::RL5Module::Tests;

	// Data validation's verdict on Asset, with the errors it gave.
	static EDataValidationResult Validated(const UDNA3Asset& Asset, TArray<FText>& OutErrors)
	{
		FDataValidationContext Context;
		const EDataValidationResult Result = Asset.IsDataValid(Context);
		TArray<FText> Warnings;
		Context.SplitIssues(Warnings, OutErrors);
		return Result;
	}

	// Whether Asset's Serialize sets a saving archive in error: one marked as the cooker's for CookTarget where it is
	// not null (its PreSave, PreSaveForCook, the caller's on the game thread), an editor's own where it is; where
	// bCollector, one that collects the save's object references.
	static bool SaveFails(UDNA3Asset& Asset, const ITargetPlatform* CookTarget, bool bCollector = false)
	{
		FObjectSaveContextData SaveContextData;
		SaveContextData.TargetPlatform = CookTarget;
		FObjectSavePackageSerializeContext SerializeContext(SaveContextData);
		FArchiveCookContext CookContext(Asset.GetPackage(), UE::Cook::ECookType::ByTheBook, UE::Cook::ECookingDLC::No, nullptr, nullptr);
		FArchiveSavePackageData SavePackageData(SerializeContext, CookTarget, CookTarget != nullptr ? &CookContext : nullptr);
		TArray<uint8> Saved;
		FMemoryWriter Writer(Saved, true);
		FObjectAndNameAsStringProxyArchive Archive(Writer, false);
		Archive.SetSavePackageData(&SavePackageData);
		Archive.ArIsObjectReferenceCollector = bCollector;
		Asset.Serialize(Archive);
		return Archive.IsError();
	}
}

// One authored image stored four ways and loaded back. As this build stores it, and stored by another library
// revision: the asset hands out its image, validates and compiles its shared rig. With its header overwritten,
// so that the load gates refuse the bytes: no image, InvalidHeader. With one word of a unit overwritten, so
// that the load gates take the bytes and the unit layout gate refuses them: no image, CorruptUnit. Each
// refused asset compiles no rig, fails data validation with the one sentence that says which gate it was and
// what to do, and logs that sentence once, however often it is asked. An image the unit layout gate refuses is
// no image an asset takes; an asset whose bytes are replaced in place by ones a gate refuses keeps no rig; the
// revisions of N2IO and DNA3 are in the cook schema the class gives, and nothing an image extension holds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetStoredImageIsHandedOutBehindItsGates,
	"RigLogic5.DNA3.Asset.AStoredImageIsHandedOutOnlyBehindItsGates",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetStoredImageIsHandedOutBehindItsGates::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InvalidAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const int32 BreakingWord = FindUnitLayoutBreakingWord(*this, *Rig.Image);
	if (BreakingWord == INDEX_NONE)
	{
		return false;
	}
	const auto AsItIs = [](UDNA3Asset&) {};
	const auto Unpatched = [](TArrayView<uint8>) {};

	const auto TestHandedOut = [this, Rigs, &Bytes](const TCHAR* What, UDNA3Asset& Asset)
	{
		TArray<FText> Errors;
		const TSharedPtr<const FDNA3Image> Image = Asset.GetImage();
		TestTrue(*FString::Printf(TEXT("%s: the asset hands out its image"), What), Image.IsValid());
		TestTrue(*FString::Printf(TEXT("%s: with the bytes that were stored"), What),
			Image.IsValid() && Image->GetBytes().Num() == Bytes.Num() && FMemory::Memcmp(Image->GetBytes().GetData(), Bytes.GetData(), Bytes.Num()) == 0);
		TestTrue(*FString::Printf(TEXT("%s: it validates"), What), Validated(Asset, Errors) == EDataValidationResult::Valid && Errors.Num() == 0);
		{
			const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, Asset);
			TestTrue(*FString::Printf(TEXT("%s: it compiles its shared rig"), What), Taken.Rig.IsValid() && static_cast<bool>(Taken.Result));
		}
	};
	{
		FStoredAsset Current;
		if (!Current.Store(*this, TEXT("CurrentImage"), Bytes, AsItIs, Unpatched))
		{
			return false;
		}
		TestHandedOut(TEXT("as this build stores it"), *Current.Asset);
	}
	{
		FStoredAsset OfAnotherRevision;
		if (!OfAnotherRevision.Store(*this, TEXT("AnotherRevision"), Bytes, [](UDNA3Asset& Asset)
			{
				Asset.AssetImportData->DNA3Revision = TEXT("0000000000000000000000000000000000000000");
			}, Unpatched))
		{
			return false;
		}
		TestHandedOut(TEXT("another library revision"), *OfAnotherRevision.Asset);
	}

	// Refused: no image, and data validation fails with one error. The one line, with the sentence that says
	// which gate it was and what to do, is logged exactly once, by the load that stored the asset: the caller
	// expects it ahead of that load.
	const auto TestRefused = [this, Rigs, &Bytes](const TCHAR* What, UDNA3Asset& Asset)
	{
		// An image handed out here would go on to a rig compiled from bytes no gate passed.
		if (!TestFalse(*FString::Printf(TEXT("%s: no image"), What), Asset.GetImage().IsValid()))
		{
			return;
		}
		TestFalse(*FString::Printf(TEXT("%s: asked again, no image"), What), Asset.GetImage().IsValid());
		TArray<FText> Errors;
		TestTrue(*FString::Printf(TEXT("%s: data validation fails with one error"), What),
			Validated(Asset, Errors) == EDataValidationResult::Invalid && Errors.Num() == 1);
		const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, Asset);
		TestFalse(*FString::Printf(TEXT("%s: no shared rig"), What), Taken.Rig.IsValid());
		TestTrue(*FString::Printf(TEXT("%s: no rig was validated"), What), static_cast<bool>(Taken.Result));
		TestFalse(*FString::Printf(TEXT("%s: asked again, no shared rig"), What), FRL5SharedRigsTestSeam::TakeRig(*Rigs, Asset).Rig.IsValid());
		TestEqual(*FString::Printf(TEXT("%s: the asset still holds its bytes"), What), FDNA3AssetTestSeam::GetBulkData(Asset)->GetImageSize(), static_cast<int64>(Bytes.Num()));
	};
	const auto BreakTheWord = [BreakingWord](TArrayView<uint8> Stored) { FMemory::Memset(Stored.GetData() + BreakingWord, 0xFF, 8); };
	{
		FStoredAsset Broken;
		AddExpectedErrorPlain(TEXT("BrokenLayout: the stored image fails the unit layout gate: CorruptUnit; import or convert the asset again"), EAutomationExpectedErrorFlags::Contains, 1);
		if (!Broken.Store(*this, TEXT("BrokenLayout"), Bytes, AsItIs, BreakTheWord))
		{
			return false;
		}
		TestRefused(TEXT("a unit the layout gate refuses"), *Broken.Asset);
	}
	{
		FStoredAsset OfABrokenHeader;
		AddExpectedErrorPlain(TEXT("BrokenHeader: the stored image fails the load gates (Header, IndexTable): InvalidHeader; import or convert the asset again"), EAutomationExpectedErrorFlags::Contains, 1);
		if (!OfABrokenHeader.Store(*this, TEXT("BrokenHeader"), Bytes, AsItIs, BreakTheHeader))
		{
			return false;
		}
		TestRefused(TEXT("a header the load gates refuse"), *OfABrokenHeader.Asset);
	}

	// The same broken bytes offered as an import's image: the asset takes none and stays as it was.
	{
		TArray<uint8> BrokenBytes(Bytes);
		BreakTheWord(BrokenBytes);
		const TSharedPtr<FDNA3Image> BrokenImage = FDNA3ImageTestSeam::Load(MoveTemp(BrokenBytes)).Image;
		UDNA3Asset* Holder = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		if (TestTrue(TEXT("the load gates take the broken bytes"), BrokenImage.IsValid()) && TestTrue(TEXT("an asset takes the authored image"), Holder->Import(Rig.Image.ToSharedRef())))
		{
			TestFalse(TEXT("and refuses the broken one"), Holder->Import(BrokenImage.ToSharedRef()));
			const TSharedPtr<const FDNA3Image> Kept = Holder->GetImage();
			TestTrue(TEXT("keeping the image it had"), Kept.Get() == Rig.Image.Get() && Kept->GetBytes().Num() == Bytes.Num());

			// Its bytes replaced in place by the broken ones: no entry keeps the rig of the image that is gone.
			const TWeakPtr<FRL5SharedRig> Compiled = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Holder).Rig;
			TestTrue(TEXT("the asset compiles its shared rig"), Compiled.IsValid());
			AddExpectedErrorPlain(Holder->GetPathName() + TEXT(": the stored image fails the unit layout gate: CorruptUnit"), EAutomationExpectedErrorFlags::Contains, 1);
			if (LoadInPlace(*this, *Holder, *Holder, BreakTheWord))
			{
				TestFalse(TEXT("holding the broken bytes it compiles none"), FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Holder).Rig.IsValid());
				FRL5SharedRigsTestSeam::Advance(*Rigs, FPlatformTime::Seconds());
				FRL5Residency::WaitForReleases();
				TestFalse(TEXT("and behind a frame's end the rig of the image that is gone is kept by no entry"), Compiled.IsValid());
			}
		}
		Holder->MarkAsGarbage();
	}

	// The cook schema the class gives, as a cook asks it: the base class's, then the revisions of N2IO and DNA3, the
	// layout version, DNA3's schema fingerprint, then what the editor's configuration appends for the class and its bases: no RigLogic 5 revision,
	// though RigLogic 5's image extension stands.
	FBlake3 OfTheClass;
	FAppendToClassSchemaContext ClassContext(&OfTheClass);
	UDNA3Asset::StaticClass()->CallAppendToClassSchema(ClassContext);
	FBlake3 OfTheBaseAndTheBuild;
	FAppendToClassSchemaContext BaseContext(&OfTheBaseAndTheBuild);
	UObject::AppendToClassSchema(BaseContext);
	BaseContext.Update(DNA3LIB_N2IO_REVISION, sizeof(DNA3LIB_N2IO_REVISION) - 1);
	BaseContext.Update(DNA3LIB_DNA3_REVISION, sizeof(DNA3LIB_DNA3_REVISION) - 1);
	{ const int32 Layout = FDNA3AssetCustomVersion::LatestVersion; BaseContext.Update(&Layout, sizeof(Layout)); }
	{ const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint(); BaseContext.Update(&Declarations, sizeof(Declarations)); }
	for (const UClass* Class = UDNA3Asset::StaticClass(); Class != nullptr; Class = Class->GetSuperClass())
	{
		FString Configured;
		if (GConfig->GetString(TEXT("AppendToClassSchema"), *Class->GetPathName(), Configured, GEditorIni))
		{
			Configured.TrimStartAndEndInline();
			if (!Configured.IsEmpty())
			{
				BaseContext.Update(*Configured, sizeof(**Configured) * Configured.Len());
			}
		}
	}
	const FBlake3Hash Schema = OfTheClass.Finalize();
	TestTrue(TEXT("the build's library revisions, the layout and the module's schema fingerprint, which the class walks for itself, are in the cook schema the class gives"),
		Schema == OfTheBaseAndTheBuild.Finalize());
	// The editor domain builds the schema on a worker of a parallel loop.
	const FBlake3Hash OnAnotherThread = Async(EAsyncExecution::Thread, []()
	{
		FBlake3 Hash;
		FAppendToClassSchemaContext Context(&Hash);
		UDNA3Asset::StaticClass()->CallAppendToClassSchema(Context);
		return Hash.Finalize();
	}).Get();
	TestTrue(TEXT("and gives the same on another thread"), OnAnotherThread == Schema);
	return true;
}

// A cook's save of an asset that hands out no image sets its archive in error, so the package is not written,
// and the asset's one line - an error, which a cook ends in failure on - is logged once however often it is
// saved. An editor's own save of that asset, and a cook's of one that hands out an image every gate passes, set no error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetCookFailsOnAnInvalidAsset,
	"RigLogic5.DNA3.Asset.ACookFailsOnAnAssetThatHandsOutNoImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetCookFailsOnAnInvalidAsset::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InvalidAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const int32 BreakingWord = FindUnitLayoutBreakingWord(*this, *Rig.Image);
	if (BreakingWord == INDEX_NONE)
	{
		return false;
	}
	const auto AsItIs = [](UDNA3Asset&) {};
	const auto Unpatched = [](TArrayView<uint8>) {};
	const ITargetPlatform* const Running = GetRunningTargetPlatform();
	{
		FStoredAsset Current;
		if (!Current.Store(*this, TEXT("CookCurrent"), Bytes, AsItIs, Unpatched))
		{
			return false;
		}
		PreSaveForCook(*Current.Asset, Running);
		TestFalse(TEXT("a cook saves an asset that hands out its image"), SaveFails(*Current.Asset, Running));
		TestFalse(TEXT("as an editor does"), SaveFails(*Current.Asset, nullptr));
	}
	const auto TestCookFails = [this, Running](const TCHAR* What, UDNA3Asset& Asset)
	{
		TestFalse(*FString::Printf(TEXT("%s: an editor's save sets no error"), What), SaveFails(Asset, nullptr));
		TestTrue(*FString::Printf(TEXT("%s: a cook's save fails"), What), SaveFails(Asset, Running));
		TestTrue(*FString::Printf(TEXT("%s: and fails again, with no second line"), What), SaveFails(Asset, Running));
		TestFalse(*FString::Printf(TEXT("%s: the asset hands out no image"), What), Asset.GetImage().IsValid());
	};
	{
		FStoredAsset OfABrokenHeader;
		// The one line is the load's, however often the asset is saved.
		AddExpectedErrorPlain(TEXT("CookBrokenHeader: the stored image fails the load gates (Header, IndexTable): InvalidHeader"), EAutomationExpectedErrorFlags::Contains, 1);
		if (!OfABrokenHeader.Store(*this, TEXT("CookBrokenHeader"), Bytes, AsItIs, BreakTheHeader))
		{
			return false;
		}
		TestCookFails(TEXT("a header the load gates refuse"), *OfABrokenHeader.Asset);
	}
	{
		FStoredAsset Broken;
		AddExpectedErrorPlain(TEXT("CookBrokenLayout: the stored image fails the unit layout gate: CorruptUnit"), EAutomationExpectedErrorFlags::Contains, 1);
		if (!Broken.Store(*this, TEXT("CookBrokenLayout"), Bytes, AsItIs, [BreakingWord](TArrayView<uint8> Stored) { FMemory::Memset(Stored.GetData() + BreakingWord, 0xFF, 8); }))
		{
			return false;
		}
		TestCookFails(TEXT("a unit the layout gate refuses"), *Broken.Asset);
	}
	return true;
}

// An image the unit layout gate takes and the semantic validation refuses - a fragment of the asset declaring no
// LOD count -: the import's gates refuse its bytes and UDNA3Asset::Import the image; handed out by an asset as a
// package saved before the gate would hand it out, a cook's save of the asset fails
// with the asset's one line each time, on the game thread and on another, and an editor's own save sets no error.
// The authored image, which passes every gate, is cooked as before.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetACookRefusesAnImageTheImportsGatesRefuse,
	"RigLogic5.DNA3.Asset.ACookRefusesAnImageTheImportsGatesRefuse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetACookRefusesAnImageTheImportsGatesRefuse::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InvalidAssetTests;

	FAuthoredRig Declaring;
	FAuthoredRig Beyond;
	TSharedPtr<FDNA3Image> Defective;
	{
		auto DNA = pma::makeScoped<dna3::DNA>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		auto BeyondFragment = AuthorRigFragment(Beyond, 1u, 1u, 1u, 0u, TEXT("none_"));
		BeyondFragment->descriptor().setNumLODs(0u);
		if (!TestTrue(TEXT("the authored fragments attach"),
			DNA->attach(AuthorRigFragment(Declaring, 1u, 0u, 2u, 0u, TEXT(""))) && DNA->attach(MoveTemp(BeyondFragment))))
		{
			return false;
		}
		const FKnownIssue PastTheCount = {dna3algo::IssueCode::LODSetBeyondDeclared, "lodSpans"};
		Defective = ToImage(*this, *DNA, &PastTheCount);
	}
	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Defective.IsValid() || !Rig.Image.IsValid())
	{
		return false;
	}
	const FDNA3ImportedImage Imported = FDNA3Image::Import(TArray<uint8>(Defective->GetBytes()));
	TestTrue(TEXT("the import's gates refuse the defective bytes, at the semantic validation"),
		!Imported.Image.IsValid() && Imported.Report.Refusal == EDNA3ImportRefusal::Semantic);

	UDNA3Asset* Holder = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestFalse(TEXT("an asset refuses the defective image, which the unit layout gate passes and no import made"), Holder->Import(Defective.ToSharedRef()));
	TestTrue(TEXT("and holds no image"), !Holder->GetImage().IsValid() && FDNA3AssetTestSeam::GetBulkData(*Holder)->GetImageSize() == 0);
	FDNA3AssetTestSeam::HandOut(*Holder, Defective.ToSharedRef());
	const ITargetPlatform* const Running = GetRunningTargetPlatform();
	PreSaveForCook(*Holder, Running);
	AddExpectedErrorPlain(Holder->GetPathName() + TEXT(": the image is not cooked: it fails the semantic validation"), EAutomationExpectedErrorFlags::Contains, 3);
	TestTrue(TEXT("a cook's save of it fails"), SaveFails(*Holder, Running));
	TestTrue(TEXT("and fails again"), SaveFails(*Holder, Running));
	TestTrue(TEXT("and on another thread"), Async(EAsyncExecution::Thread, [Holder, Running]() { return SaveFails(*Holder, Running); }).Get());
	TestFalse(TEXT("an editor's own save of it sets no error"), SaveFails(*Holder, nullptr));
	TestFalse(TEXT("a cook save's reference collector is set in no error"), SaveFails(*Holder, Running, true));
	TestTrue(TEXT("the asset hands out the image it took"), Holder->GetImage().Get() == Defective.Get());

	UDNA3Asset* Sound = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TArray<uint8> Cooked;
	TestTrue(TEXT("an asset takes the authored image and a cook saves it"), Sound->Import(Rig.Image.ToSharedRef()) && CookSave(*Sound, Cooked) && !Cooked.IsEmpty());
	Holder->MarkAsGarbage();
	Sound->MarkAsGarbage();
	return true;
}

// A cook writes a package on the game thread or, where it saves on several threads, on another. The load's
// outcome is read by a save on another thread: no error for an asset that hands out an image every gate passes;
// the error, with the load's one line and no second one, for an asset that hands out none. A save's
// reference collectors, whose error state nobody reads, are set in no error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetCookSaveOnAnotherThread,
	"RigLogic5.DNA3.Asset.ACookSaveOnAnotherThreadReadsTheOutcomeOfTheLoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetCookSaveOnAnotherThread::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InvalidAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const auto AsItIs = [](UDNA3Asset&) {};
	const auto Unpatched = [](TArrayView<uint8>) {};
	const ITargetPlatform* const Running = GetRunningTargetPlatform();
	const auto CookSaveFailsOnAnotherThread = [Running](UDNA3Asset& Asset, bool bCollector)
	{
		return Async(EAsyncExecution::Thread, [&Asset, Running, bCollector]() { return SaveFails(Asset, Running, bCollector); }).Get();
	};
	{
		FStoredAsset Current;
		if (!Current.Store(*this, TEXT("ThreadCurrent"), Bytes, AsItIs, Unpatched))
		{
			return false;
		}
		PreSaveForCook(*Current.Asset, Running);
		TestFalse(TEXT("an asset that hands out its image saves on another thread"), CookSaveFailsOnAnotherThread(*Current.Asset, false));
	}
	{
		FStoredAsset OfABrokenHeader;
		AddExpectedErrorPlain(TEXT("ThreadBrokenHeader: the stored image fails the load gates (Header, IndexTable): InvalidHeader"), EAutomationExpectedErrorFlags::Contains, 1);
		if (!OfABrokenHeader.Store(*this, TEXT("ThreadBrokenHeader"), Bytes, AsItIs, BreakTheHeader))
		{
			return false;
		}
		TestTrue(TEXT("an asset that hands out none fails its save on another thread, with no second line"), CookSaveFailsOnAnotherThread(*OfABrokenHeader.Asset, false));
	}
	{
		FStoredAsset Collected;
		AddExpectedErrorPlain(TEXT("ThreadCollected: the stored image fails the load gates (Header, IndexTable): InvalidHeader"), EAutomationExpectedErrorFlags::Contains, 1);
		if (!Collected.Store(*this, TEXT("ThreadCollected"), Bytes, AsItIs, BreakTheHeader))
		{
			return false;
		}
		TestFalse(TEXT("a cook save's reference collector is set in no error by an asset that hands out no image"), SaveFails(*Collected.Asset, Running, true));
		TestFalse(TEXT("nor on another thread"), CookSaveFailsOnAnotherThread(*Collected.Asset, true));
	}
	return true;
}

#endif
