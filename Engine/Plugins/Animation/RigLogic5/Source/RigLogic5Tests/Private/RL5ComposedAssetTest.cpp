// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetImportData.h"
#include "DNA3Image.h"
#include "RL5AnimInstance.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5MeshMapping.h"
#include "RL5Residency.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Animation/AnimCurveTypes.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Containers/ArrayView.h"
#include "Containers/StringConv.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"

#include <dna3/Fragment.h>
#include <dna3/views/Descriptor.h>
#include <dna3algo/Validation.h>
#include <n2io/PersistentId.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/riglogic/Configuration.h>
#include <riglogic5/riglogic/Modules.h>
#include <riglogic5/riglogic/RigInstance.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/types/AddressSpace.h>

namespace UE::RL5Module::ComposedAssetTests
{
	using namespace UE::RL5Module::Tests;

	template <typename TextType>
	inline FString TextOf(const TextType& Text)
	{
		const int32 Length = static_cast<int32>(Text.length());
		if (Length == 0)
		{
			return FString();
		}
		const FUTF8ToTCHAR Converted(Text.data(), Length);
		return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
	}

	// The six as Image holds them, in ImageTagsOf's form, read through a locked image, of the asset AssetId
	// names: its first fragment's database id and names, its LOD count, the image's fragment count.
	inline FString ImageTagsHeldOf(const FDNA3Image& Image, uint32 AssetId)
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Image.TryLock();
		const av::ArrayView<const dna3::Fragment* const> Fragments = Locked->GetDNA().fragments();
		const dna3::Fragment* First = nullptr;
		uint32 NumLODs = 0;
		for (const dna3::Fragment* Fragment : Fragments)
		{
			if (static_cast<uint32>(Fragment->assetId()) == AssetId)
			{
				First = First != nullptr ? First : Fragment;
				NumLODs = FMath::Max(NumLODs, static_cast<uint32>(Fragment->descriptor().numLODs()));
			}
		}
		return First == nullptr ? FString() : FString::Printf(TEXT("DatabaseId=%u, DatabaseName=%s, AssetId=%u, AssetName=%s, NumLODs=%u, NumFragments=%u"),
			static_cast<uint32>(First->databaseId()), *TextOf(First->descriptor().databaseName()), AssetId, *TextOf(First->descriptor().assetName()), NumLODs, static_cast<uint32>(Fragments.size()));
	}
}

// What an asset holds. Under a composition an asset takes the image of the composing asset and its member,
// names the composition, is of the composing asset - its id, its name, its LOD count, not the member's
// longer one - and describes each fragment under its DNA3 asset. It refuses, its serialized state and the
// image it hands out as they were: an image holding a fragment of an asset the composition does not name;
// an image no fragment of which holds the composition, the member alone; the whole character under an id
// its fragment holds no composition of; and an image of two DNA3 assets with no composition named. A
// member the image lacks is no refusal: it takes the composing asset alone under its composition. An image
// of one DNA3 asset with no composition named is taken as ever, and names none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetTakesTheAssetsOneCompositionNames,
	"RigLogic5.DNA3.Asset.AnAssetTakesTheAssetsOneCompositionNamesAndNoOther",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetTakesTheAssetsOneCompositionNames::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	const FComposedRig WithUnnamed = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member | FComposedRig::Unnamed);
	const FComposedRig MemberAlone = AuthorComposedRig(*this, FComposedRig::Member);
	const FComposedRig ComposingAlone = AuthorComposedRig(*this, FComposedRig::Composing);
	if (!Whole.Image.IsValid() || !WithUnnamed.Image.IsValid() || !MemberAlone.Image.IsValid() || !ComposingAlone.Image.IsValid())
	{
		return false;
	}
	const n2io::PersistentId Composition = Whole.Composition;
	TestTrue(TEXT("the composition has one id whichever assets an image holds"),
		WithUnnamed.Composition == Composition && MemberAlone.Composition == Composition && ComposingAlone.Composition == Composition);

	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestTrue(TEXT("an asset takes the composing asset and its member under their composition"), Asset->Import(Whole.Image.ToSharedRef(), Composition));
	TestTrue(TEXT("it names the composition and is of the composing asset: its id, its name, its LOD count"),
		Asset->GetComposition() == Composition && RegistryTag(*Asset, TEXT("AssetId")) == TEXT("1") && RegistryTag(*Asset, TEXT("AssetName")) == TEXT("node test rig") &&
		RegistryTag(*Asset, TEXT("NumLODs")) == FString::FromInt(static_cast<int32>(FComposedRig::NumLODs)));
	TestTrue(TEXT("it describes each fragment under its DNA3 asset"), Describes(*Asset, {1u, 2u}));
	TestTrue(TEXT("it hands out the image it took"), Asset->GetImage() == Whole.Image);

	const TArray<uint8> State = SerializedState(*Asset);
	const auto Refuses = [this, Asset, &State, &Whole](const TCHAR* What, const TSharedPtr<FDNA3Image>& Image, n2io::PersistentId Named)
	{
		const bool bTaken = Asset->Import(Image.ToSharedRef(), Named);
		TestTrue(*FString::Printf(TEXT("%s is refused, the asset's state and the image it hands out as they were"), What),
			!bTaken && SerializedState(*Asset) == State && Asset->GetImage() == Whole.Image);
	};
	Refuses(TEXT("an image holding a fragment of an asset the composition does not name"), WithUnnamed.Image, Composition);
	Refuses(TEXT("an image no fragment of which holds the composition"), MemberAlone.Image, Composition);
	Refuses(TEXT("an image under an id its fragment holds no composition of"), Whole.Image, Whole.Rigs[0].JointIds[0]);
	Refuses(TEXT("an image of two DNA3 assets with no composition named"), Whole.Image, n2io::PersistentId());

	TestTrue(TEXT("an asset takes the composing asset alone under its composition: a member the image lacks is no refusal"),
		Asset->Import(ComposingAlone.Image.ToSharedRef(), Composition) && Asset->GetComposition() == Composition && Describes(*Asset, {1u}));
	TestTrue(TEXT("an asset takes an image of one DNA3 asset with no composition named, names none and is of that asset"),
		Asset->Import(MemberAlone.Image.ToSharedRef()) && Asset->GetComposition() == n2io::PersistentId() && RegistryTag(*Asset, TEXT("AssetId")) == TEXT("2")
		&& RegistryTag(*Asset, TEXT("NumLODs")) == FString::FromInt(static_cast<int32>(FComposedRig::NumMemberLODs)) && Describes(*Asset, {2u}));
	Asset->MarkAsGarbage();
	return true;
}

// What the registry tags show of an asset's image is what its import data holds, which Import writes from the
// image: for an image of one DNA3 asset, for one of a named database of an id other than 0 and for a composed
// character, the six tags are, by name, what a locked image holds - its asset's first fragment's database id
// and names, its LOD count, its fragment count - as taken and as a save and a load give them back. A tag
// follows its import data written over, the image as it was.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetTheTagsAreWhatTheImportDataHoldsOfTheImage,
	"RigLogic5.DNA3.Asset.TheRegistryTagsAreWhatTheImportDataHoldsOfTheImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetTheTagsAreWhatTheImportDataHoldsOfTheImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	const FComposedRig MemberAlone = AuthorComposedRig(*this, FComposedRig::Member);
	FAuthoredRig InADatabaseRig;
	auto InADatabase = AuthorRigFragment(InADatabaseRig, 2u, 0u, 3u, 0u, TEXT(""));
	const bool bRemapped = static_cast<bool>(InADatabase->remap(n2io::DatabaseId{7u}, static_cast<n2io::AssetId>(2u), static_cast<n2io::FragmentId>(0u)));
	if (bRemapped)
	{
		auto Descriptor = InADatabase->descriptor();
		SetText(Descriptor.databaseName(), TEXT("tagged database"));
	}
	const TSharedPtr<FDNA3Image> NamedDatabase = bRemapped ? ToImage(*this, std::move(InADatabase)) : nullptr;
	if (!Whole.Image.IsValid() || !MemberAlone.Image.IsValid() || !TestTrue(TEXT("the fragment of a named database is authored"), NamedDatabase.IsValid()))
	{
		return false;
	}

	struct FCase
	{
		const TCHAR* What;
		const TCHAR* Package;
		const FDNA3Image& Image;
		n2io::PersistentId Composition;
		uint32 AssetId;
	};
	const FCase Cases[] = {
		{TEXT("an image of one DNA3 asset"), TEXT("TaggedOneAsset"), *MemberAlone.Image, n2io::PersistentId(), 2u},
		{TEXT("an image of a named database"), TEXT("TaggedNamedDatabase"), *NamedDatabase, n2io::PersistentId(), 2u},
		{TEXT("a composed character"), TEXT("TaggedComposedCharacter"), *Whole.Image, Whole.Composition, 1u},
	};
	TestTrue(TEXT("the image of a named database holds its id and its name"),
		ImageTagsHeldOf(*NamedDatabase, 2u).StartsWith(TEXT("DatabaseId=7, DatabaseName=tagged database, "), ESearchCase::CaseSensitive));
	for (const FCase& Case : Cases)
	{
		const FString Held = ImageTagsHeldOf(Case.Image, Case.AssetId);
		TestFalse(*FString::Printf(TEXT("%s: the image holds a fragment of the asset"), Case.What), Held.IsEmpty());
		FString Taken;
		FStoredAsset Stored;
		if (!Stored.Store(*this, Case.Package, Case.Image.GetBytes(), [&Taken](UDNA3Asset& Asset) { Taken = ImageTagsOf(Asset); }, [](TArrayView<uint8>) {}, Case.Composition))
		{
			return false;
		}
		const TSharedPtr<const FDNA3Image> Loaded = Stored.Asset->GetImage();
		TestEqual(*FString::Printf(TEXT("%s: as taken, the six tags are what the image holds"), Case.What), Taken, Held);
		TestEqual(*FString::Printf(TEXT("%s: as loaded, the same six"), Case.What), ImageTagsOf(*Stored.Asset), Held);
		if (TestNotNull(*FString::Printf(TEXT("%s: the loaded asset has its import data"), Case.What), Stored.Asset->AssetImportData.Get()) &&
			TestTrue(*FString::Printf(TEXT("%s: and hands out an image"), Case.What), Loaded.IsValid()))
		{
			Stored.Asset->AssetImportData->AssetName = TEXT("written over");
			TestEqual(*FString::Printf(TEXT("%s: a tag follows the import data written over"), Case.What), RegistryTag(*Stored.Asset, TEXT("AssetName")), FString(TEXT("written over")));
			TestEqual(*FString::Printf(TEXT("%s: the loaded image holds what was taken, as it was"), Case.What), ImageTagsHeldOf(*Loaded, Case.AssetId), Held);
		}
	}
	return true;
}

// The six tags of an asset with no import data - a cooked package's in an editor - are what its whole image holds,
// whatever the registry holds of it on disk: a record written while the import data named another asset name is not
// read. ImageSize stands throughout. The package's cooked flag and its import data are set by the test, which leaves
// the registry holding no record of the package.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetACookedAssetsTagsAreWhatTheRegistryHoldsOnDisk,
	"RigLogic5.DNA3.Asset.AnAssetWithNoImportDataTagsWhatItsWholeImageHoldsWhateverTheRegistryHoldsOfIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetACookedAssetsTagsAreWhatTheRegistryHoldsOnDisk::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	IAssetRegistry* Registry = IAssetRegistry::Get();
	FStoredAsset Stored;
	if (!Whole.Image.IsValid() || !TestNotNull(TEXT("the asset registry"), Registry)
		|| !Stored.Store(*this, TEXT("TaggedCooked"), Whole.Image->GetBytes(), [](UDNA3Asset&) {}, [](TArrayView<uint8>) {}, Whole.Composition))
	{
		return false;
	}
	UDNA3Asset& Asset = *Stored.Asset;
	UPackage* Package = Asset.GetPackage();
	UDNA3AssetImportData* const ImportData = Asset.AssetImportData.Get();
	const FString Held = ImageTagsHeldOf(*Whole.Image, 1u);
	if (!TestNotNull(TEXT("the loaded asset has its import data"), ImportData) || !TestEqual(TEXT("whose six tags are what the image holds"), ImageTagsOf(Asset), Held))
	{
		return false;
	}
	const auto AsCooked = [&Asset, Package, ImportData](bool bCooked)
	{
		Asset.AssetImportData = bCooked ? nullptr : ImportData;
		if (bCooked)
		{
			Package->SetPackageFlags(PKG_Cooked);
		}
		else
		{
			Package->ClearPackageFlags(PKG_Cooked);
		}
	};

	Registry->PackageDeleted(Package);
	AsCooked(true);
	TestEqual(TEXT("cooked, with no record on disk: the six its whole image holds"), ImageTagsOf(Asset), Held);
	TestFalse(TEXT("and ImageSize"), RegistryTag(Asset, TEXT("ImageSize")).IsEmpty());
	AsCooked(false);

	const FString AsTaken = ImportData->AssetName;
	ImportData->AssetName = TEXT("written over");
	TArray<FAssetData> Saved;
	Saved.Emplace(&Asset);
	Registry->AssetsSaved(MoveTemp(Saved));
	ImportData->AssetName = AsTaken;
	Asset.AssetImportData = nullptr;
	TestEqual(TEXT("not cooked, with no import data and a record on disk naming another asset name: the six its whole image holds"), ImageTagsOf(Asset), Held);
	AsCooked(true);
	TestEqual(TEXT("cooked, with that record on disk: the six its whole image holds, none of the record's"), ImageTagsOf(Asset), Held);
	TestFalse(TEXT("and ImageSize"), RegistryTag(Asset, TEXT("ImageSize")).IsEmpty());
	AsCooked(false);
	Registry->PackageDeleted(Package);
	return TestEqual(TEXT("its import data back, the six are its own again"), ImageTagsOf(Asset), Held);
}

// A composed asset through a package. Saved into a package while its image passes every gate, dropped from
// memory and loaded back into another object, an asset holding a composed character hands out the image
// that was saved, byte for byte, names the composition and is of the composing asset - its id, its name,
// its LOD count - and describes each fragment under its own DNA3 asset. Its shared rig is created under the
// composition the package stored and evaluates at each LOD of the character, bit for bit, what the shared
// rig of an asset holding the image evaluated before the save and what the library's own rig under the
// composition evaluates.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAComposedAssetLoadsBackFromItsPackage,
	"RigLogic5.DNA3.Asset.AComposedAssetLoadsBackFromItsPackage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAComposedAssetLoadsBackFromItsPackage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!Whole.Image.IsValid() || !TestNotNull(TEXT("the shared rigs are there"), Rigs))
	{
		return false;
	}
	UDNA3Asset* BeforeTheSave = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const TSharedPtr<FRL5SharedRig> SharedBeforeTheSave = BeforeTheSave->Import(Whole.Image.ToSharedRef(), Whole.Composition) ? FRL5SharedRigsTestSeam::TakeRig(*Rigs, *BeforeTheSave).Rig : nullptr;
	if (!TestTrue(TEXT("an asset takes the composed character and its shared rig is created"), SharedBeforeTheSave.IsValid()))
	{
		return false;
	}
	const TArray<TArray<float>> Expected = EvaluatedAtEachLOD(SharedBeforeTheSave->GetRigLogic());
	const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(Whole.Image->TryLock(), Whole.Composition, SharedBeforeTheSave->GetRigLogic());
	TestTrue(TEXT("before the save the asset's shared rig evaluates at each LOD, bit for bit, as the library's own rig under the composition"),
		LibraryRig && AreTheSameAtEachLOD(Expected, EvaluatedAtEachLOD(*LibraryRig, SharedBeforeTheSave->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))));
	BeforeTheSave->MarkAsGarbage();

	const TArray<uint8> Bytes(Whole.Image->GetBytes());
	FStoredAsset Stored;
	if (!Stored.Store(*this, TEXT("ComposedPackage"), Bytes, [](UDNA3Asset&) {}, [](TArrayView<uint8>) {}, Whole.Composition))
	{
		return false;
	}
	const TSharedPtr<const FDNA3Image> Loaded = Stored.Asset->GetImage();
	if (!TestTrue(TEXT("the loaded asset hands out its image, whole"), Loaded.IsValid() && !Loaded->IsStreamed()))
	{
		return false;
	}
	TestTrue(TEXT("an image read from the package, byte for byte the one that was saved"), Loaded != Whole.Image && HoldSameBytes(Loaded->GetBytes(), Bytes));
	return TestHoldsTheComposedCharacter(*this, TEXT("the loaded asset"), *Stored.Asset, Whole.Composition, SharedBeforeTheSave->GetRigLogic(), TConstArrayView<FAuthoredRig>(Whole.Rigs, 2));
}

// The composition in the rig. Created under the composition, the rig of a composed character has the composing
// asset's LODs, where the rig of the same image under none has the longest axis'; an id no fragment holds
// refuses the rig. With every raw control at 1 it evaluates, at each of its LODs and bit for bit in every
// output space, as the library's own rig under the composition: at LOD 0 the composing asset at its LOD 0
// with the member at its LOD 3 - which is what the rig on one axis evaluates at LOD 0, the member's objects
// being active there too - and at LOD 1 the member at its LOD 4, where nothing of it is active, which the
// rig on one axis evaluates at its LOD 4 and not at its LOD 1.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ARigUnderACompositionEvaluatesEachMemberAtItsPairedLOD,
	"RigLogic5.RL5.Evaluate.ARigUnderACompositionEvaluatesEachMemberAtItsPairedLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ARigUnderACompositionEvaluatesEachMemberAtItsPairedLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	if (!Whole.Image.IsValid())
	{
		return false;
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = Whole.Image->TryLock();
	FRL5Configuration UnderTheComposition;
	UnderTheComposition.Composition = Whole.Composition;
	const TSharedPtr<FRL5RigLogic> Composed = ValueOrNull(FRL5RigLogic::Create(LockedWhole, UnderTheComposition));
	const TSharedPtr<FRL5RigLogic> OnOneAxis = ValueOrNull(FRL5RigLogic::Create(LockedWhole, FRL5Configuration()));
	if (!TestTrue(TEXT("the image compiles under its composition and under none"), Composed.IsValid() && OnOneAxis.IsValid()))
	{
		return false;
	}
	TestTrue(TEXT("under the composition the rig has the composing asset's LODs, under none the longest axis'"),
		Composed->GetLibraryRig().lods().length() == FComposedRig::NumLODs && OnOneAxis->GetLibraryRig().lods().length() == FComposedRig::NumMemberLODs);

	FRL5Configuration UnderAnIdNoFragmentHolds;
	UnderAnIdNoFragmentHolds.Composition = Whole.Rigs[0].JointIds[0];
	TestFalse(TEXT("an id that is no composition of the image refuses the rig"), FRL5RigLogic::Create(LockedWhole, UnderAnIdNoFragmentHolds).HasValue());

	rl5::Configuration LibraryConfiguration;
	LibraryConfiguration.composition = Whole.Composition;
	const pma::ScopedPtr<rl5::Modules> Modules{rl5::Modules::builtins()};
	const pma::ScopedPtr<rl5::RigLogic> LibraryRig{rl5::RigLogic::create(LockedWhole->GetDNA(), *Modules, &LibraryConfiguration)};
	if (!TestTrue(TEXT("the library's own rig is created under the composition"), static_cast<bool>(LibraryRig)))
	{
		return false;
	}
	const rl5::ControlList RawControls = Composed->GetLibraryRig().controls(rl5::ControlType::Raw);
	TestEqual(TEXT("the raw controls of both assets are the rig's inputs"), static_cast<int32>(RawControls.length()), 2 * FAuthoredRig::NumControls);
	for (uint32 LOD = 0; LOD < FComposedRig::NumLODs; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u the rig evaluates, bit for bit, as the library's own rig under the composition"), LOD),
			AreTheSameValues(EvaluatedAt(*Composed, LOD), EvaluatedAt(*LibraryRig, RawControls, LOD)));
	}
	const TArray<float> AtTheLastLOD = EvaluatedAt(*Composed, 1u);
	TestTrue(TEXT("at LOD 0 the member is evaluated at a LOD its objects are active at, as the rig on one axis evaluates it at LOD 0"),
		AreTheSameValues(EvaluatedAt(*Composed, 0u), EvaluatedAt(*OnOneAxis, 0u)));
	TestTrue(TEXT("at LOD 1 the member is evaluated at its LOD 4, as the rig on one axis evaluates it at LOD 4"),
		AreTheSameValues(AtTheLastLOD, EvaluatedAt(*OnOneAxis, 4u)));
	TestFalse(TEXT("and not at its LOD 1, where the rig on one axis moves the member's joints"),
		AreTheSameValues(AtTheLastLOD, EvaluatedAt(*OnOneAxis, 1u)));
	return true;
}

// The names of a composed character. Read under the composition, a member's pairs come from the chunks of its
// own axis, and its mesh is active at the rig's LOD the composition pairs with a LOD its chunk states: here the
// rig's LOD 0, with the composing asset's mesh, and not the rig's LOD 1. Read under no composition every fragment
// is on the rig's axis: the member's pairs are read where its chunk states a LOD of that axis, and its mesh is
// active at each LOD its chunk states. The shared rig of an asset holding
// the composed character is created under the asset's composition and reads its names under it; a residency
// is of its asset's image and composition both.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingAMembersMeshesAreActiveAtItsPairedLOD,
	"RigLogic5.RL5.MeshMapping.AMembersMeshesAreActiveAtItsPairedLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingAMembersMeshesAreActiveAtItsPairedLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	if (!Whole.Image.IsValid())
	{
		return false;
	}
	const n2io::PersistentId ComposingMesh = Whole.Rigs[0].MeshId;
	const n2io::PersistentId MemberMesh = Whole.Rigs[1].MeshId;
	const auto ArePaired = [&Whole](const FRL5RigNames& Names)
	{
		bool bPaired = Names.MeshChannels.Num() == 2 * FAuthoredRig::NumControls;
		for (int32 Pair = 0; bPaired && Pair < Names.MeshChannels.Num(); ++Pair)
		{
			const int32 Rig = Pair / FAuthoredRig::NumControls;
			bPaired = Names.MeshChannels[Pair].Mesh == Whole.Rigs[Rig].MeshId && Names.MeshChannels[Pair].Channel == Whole.Rigs[Rig].ChannelIds[Pair % FAuthoredRig::NumControls];
		}
		return bPaired;
	};

	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = Whole.Image->TryLock();
	const FRL5RigNames Composed = FRL5RigNames::Read(LockedWhole, FComposedRig::NumLODs, Whole.Composition);
	TestTrue(TEXT("under the composition the pairs of both assets are read, the member's from a unit of its own axis past the rig's units"), ArePaired(Composed));
	TestTrue(TEXT("the member's mesh is active at the rig's LOD 0, which the composition pairs with the LOD it is stored at, with the composing asset's"),
		Composed.ActiveMeshes.Num() == 2 && Composed.ActiveMeshes[0] == TArray<n2io::PersistentId>({ComposingMesh, MemberMesh}));
	TestTrue(TEXT("and no mesh at the rig's LOD 1"), Composed.ActiveMeshes.Num() == 2 && Composed.ActiveMeshes[1].IsEmpty());

	const FRL5RigNames OnTheRigsAxis = FRL5RigNames::Read(LockedWhole, FComposedRig::NumLODs, n2io::PersistentId());
	// The member's chunk 3 states LODs 0 to 3, the composing asset's chunk 0 LOD 0 alone.
	TestTrue(TEXT("under no composition and the same LOD count the member's pairs, in a chunk stating both LODs, are read"), ArePaired(OnTheRigsAxis));
	TestTrue(TEXT("and its mesh is active at both LODs, the composing asset's at the first alone"),
		OnTheRigsAxis.ActiveMeshes.Num() == 2 && OnTheRigsAxis.ActiveMeshes[0] == TArray<n2io::PersistentId>({ComposingMesh, MemberMesh}) && OnTheRigsAxis.ActiveMeshes[1] == TArray<n2io::PersistentId>({MemberMesh}));
	const FRL5RigNames OnOneAxis = FRL5RigNames::Read(LockedWhole, FComposedRig::NumMemberLODs, n2io::PersistentId());
	TestTrue(TEXT("under no composition and the longest axis' LOD count each mesh is active at the LODs its chunk states"),
		ArePaired(OnOneAxis) && OnOneAxis.ActiveMeshes.Num() == 5 && OnOneAxis.ActiveMeshes[0] == TArray<n2io::PersistentId>({ComposingMesh, MemberMesh})
		&& OnOneAxis.ActiveMeshes[1] == TArray<n2io::PersistentId>({MemberMesh}) && OnOneAxis.ActiveMeshes[2] == TArray<n2io::PersistentId>({MemberMesh}) && OnOneAxis.ActiveMeshes[3] == TArray<n2io::PersistentId>({MemberMesh}) && OnOneAxis.ActiveMeshes[4].IsEmpty());

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (TestNotNull(TEXT("the shared rigs are there"), Rigs) && TestTrue(TEXT("an asset takes the composed character"), Asset->Import(Whole.Image.ToSharedRef(), Whole.Composition)))
	{
		const TSharedPtr<FRL5SharedRig> Shared = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig;
		if (TestTrue(TEXT("the asset's shared rig is created"), Shared.IsValid()))
		{
			TestEqual(TEXT("under the asset's composition: it has the composing asset's LODs"), static_cast<uint32>(Shared->GetRigLogic().GetLibraryRig().lods().length()), FComposedRig::NumLODs);
			FAnimNodeFixture Fixture;
			if (Fixture.BuildMesh(*this, false))
			{
				TestEqual(TEXT("and its names are read under it: a mesh's mapping counts the pairs of both assets"),
					PublishedMappingOf(*this, *Shared, *Asset, *Fixture.Mesh, ERL5NameCheck::Skip).IsValid() ? FRL5SharedRigsTestSeam::GetSummary(*Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping).MorphTargets : -1, 2 * FAuthoredRig::NumControls);
			}
		}
		const FComposedRig ComposingAlone = AuthorComposedRig(*this, FComposedRig::Composing);
		if (ComposingAlone.Image.IsValid() && TestTrue(TEXT("the asset takes the composing asset alone under its composition"), Asset->Import(ComposingAlone.Image.ToSharedRef(), Whole.Composition)))
		{
			const TSharedPtr<FRL5Residency> UnderTheComposition = Rigs->GetResidency(*Asset);
			TestTrue(TEXT("the same image taken under no composition is another residency's: its rig is created again"),
				Asset->Import(ComposingAlone.Image.ToSharedRef()) && UnderTheComposition.IsValid() && Rigs->GetResidency(*Asset) != UnderTheComposition);
		}
	}
	Asset->MarkAsGarbage();
	return true;
}

// One node of a composed asset. On a mesh built of the joints and the morph targets of both assets, the node
// of an asset holding the composed character is bound to the asset's one shared rig and writes, at each mesh
// LOD, the pose and the curves the library's own rig under the composition computes at it, bit for bit. At
// LOD 0, which the composition pairs with the member's LOD 3: the bones, the animated maps and the morph
// targets of both assets - the member's mesh, stored at its LOD 3, is active at the rig's LOD 0 by that
// pairing alone. At LOD 1, paired with the member's LOD 4, where nothing of either asset is active: the
// source pose, and no curve of the rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeOneNodeOfAComposedAssetEvaluatesEachMemberAtItsPairedLOD,
	"RigLogic5.RL5.AnimNode.OneNodeOfAComposedAssetEvaluatesEachMemberAtItsPairedLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeOneNodeOfAComposedAssetEvaluatesEachMemberAtItsPairedLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!Whole.Image.IsValid() || !TestNotNull(TEXT("the shared rigs are there"), Rigs))
	{
		return false;
	}
	FAnimNodeFixture Fixture;
	const TCHAR* const Prefixes[] = {TEXT(""), TEXT("body_")};
	Fixture.BuildSkeletalMesh(Prefixes);
	if (!Fixture.BuildAsset(*this, Whole.Image, Whole.Composition, true))
	{
		return false;
	}
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<FRL5SharedRig> Shared = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Fixture.Asset).Rig;
	if (!TestTrue(TEXT("the asset's shared rig is created"), Shared.IsValid()))
	{
		return false;
	}
	const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(Whole.Image->TryLock(), Whole.Composition, Shared->GetRigLogic());
	if (!TestTrue(TEXT("the library's own rig under the composition is created, with the composing asset's LODs"), LibraryRig && LibraryRig->lods().length() == FComposedRig::NumLODs))
	{
		return false;
	}

	// The composing asset's two controls, then the member's.
	const float ControlValues[] = {1.0f, 0.5f, 0.75f, 0.25f};
	Fixture.SetControls(ControlValues);
	const TConstArrayView<FAuthoredRig> OfTheCharacter(Whole.Rigs, 2);
	for (uint32 LOD = 0; LOD < FComposedRig::NumLODs; ++LOD)
	{
		Fixture.SetMeshLOD(static_cast<int32>(LOD));
		Fixture.Tick();
		const FRL5RigInstance* Evaluated = Fixture.Native()->GetRigInstance();
		TestTrue(*FString::Printf(TEXT("mesh LOD %u: the node evaluates one instance, of the asset's shared rig, at that LOD"), LOD),
			Evaluated != nullptr && &Evaluated->GetRigLogic() == &Shared->GetRigLogic() && Evaluated->GetLibraryInstance().lod(0u) == LOD);
		FAnimNodeFixture::FExpected Expected;
		if (!Fixture.Expect(*this, *LibraryRig, LOD, OfTheCharacter, ControlValues, Expected))
		{
			return false;
		}
		for (FAnimNodeFixture::FExpected::FRig& Rig : Expected.Rigs)
		{
			Rig.bEvaluated = LOD == 0;
			Rig.bMeshActive = LOD == 0;
		}
		Fixture.TestIsExpected(*this, *FString::Printf(TEXT("mesh LOD %u"), LOD), Expected);
		if (LOD == 0)
		{
			const TArray<FTransform>& ReferencePose = Fixture.Mesh->GetRefSkeleton().GetRefBonePose();
			const UE::Anim::FCurveElement* MembersCurve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurve(Prefixes[1], 0));
			TestTrue(TEXT("literal: at LOD 0 the member's first control moves its jaw and writes its morph target"),
				!Fixture.BoneSpace[FAuthoredRig::NumJoints + 1].Equals(ReferencePose[FAuthoredRig::NumJoints + 1], 1.0e-3) && MembersCurve != nullptr && MembersCurve->Value == 0.75f);
		}
	}
	return true;
}

// A member without a stored cell. A composition whose entry for its member is empty pairs the member's LODs
// with the rig's own: the member's mesh, stored at its LOD 0, is active at the rig's LOD 0 beside the
// composing asset's and at no other, and the active meshes are, at every LOD of the rig and mesh for mesh,
// those the library's own rig under the composition evaluates there.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5MeshMappingAMemberWithoutAStoredCellIsReadAtTheRigsLOD,
	"RigLogic5.RL5.MeshMapping.AMemberWithoutAStoredCellIsReadAtTheRigsLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5MeshMappingAMemberWithoutAStoredCellIsReadAtTheRigsLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, 0u, TConstArrayView<n2io::UnitId>());
	if (!Whole.Image.IsValid())
	{
		return false;
	}
	FRL5Configuration UnderTheComposition;
	UnderTheComposition.Composition = Whole.Composition;
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = Whole.Image->TryLock();
	const TSharedPtr<FRL5RigLogic> Composed = ValueOrNull(FRL5RigLogic::Create(LockedWhole, UnderTheComposition));
	if (!TestTrue(TEXT("the image compiles under its composition"), Composed.IsValid()))
	{
		return false;
	}
	const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(LockedWhole, Whole.Composition, *Composed);
	if (!TestTrue(TEXT("the library's own rig under the composition is created"), static_cast<bool>(LibraryRig)))
	{
		return false;
	}
	const FRL5RigNames Names = FRL5RigNames::Read(LockedWhole, FComposedRig::NumLODs, Whole.Composition);
	TestTrue(TEXT("the active meshes are, at every LOD of the rig and mesh for mesh, those the library's own rig evaluates there"),
		Names.ActiveMeshes == EvaluatedMeshes(*LibraryRig, LockedWhole->GetDNA()));
	TestTrue(TEXT("both assets' meshes are active at the rig's LOD 0 and none at its LOD 1"),
		Names.ActiveMeshes.Num() == 2 && Names.ActiveMeshes[0] == TArray<n2io::PersistentId>({Whole.Rigs[0].MeshId, Whole.Rigs[1].MeshId}) && Names.ActiveMeshes[1].IsEmpty());
	return true;
}


// A rig's end writes the record the rig holds and looks no module up: its destruction on the game thread is counted there,
// read behind the rig's end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigARigDestroyedBehindItsModulesShutdownIsNotFatal,
	"RigLogic5.RL5.SharedRig.ARigDestroyedBehindItsModulesShutdownIsNotFatal",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigARigDestroyedBehindItsModulesShutdownIsNotFatal::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	TSharedPtr<FRL5SharedRig> Shared = Authored.Image.IsValid() ? ValueOrNull(FRL5SharedRig::Create(Authored.Image->TryLock(), FRL5Configuration(), FRL5RigLOD())) : nullptr;
	if (!TestTrue(TEXT("the shared rig is made"), Shared.IsValid()))
	{
		return false;
	}
	const TSharedRef<const FRL5ReleaseCounts> Record = FRL5SharedRigsTestSeam::GetTestRecord(*Shared);
	TestEqual(TEXT("a standing rig counts no end"), Record->NumRigsDestroyedOnTheGameThread, 0u);
	Shared.Reset();
	TestEqual(TEXT("its end on the game thread is counted in its own record"), Record->NumRigsDestroyedOnTheGameThread, 1u);
	return true;
}

// A purge behind a collection that collected no mesh the rig holds a holder of lets go of nothing, and says so.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigAPurgeThatCollectedNoMeshLetsGoOfNothing,
	"RigLogic5.RL5.SharedRig.APurgeThatCollectedNoMeshLetsGoOfNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigAPurgeThatCollectedNoMeshLetsGoOfNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedAssetTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	const TSharedPtr<FRL5SharedRig> Shared = Authored.Image.IsValid() ? ValueOrNull(FRL5SharedRig::Create(Authored.Image->TryLock(), FRL5Configuration(), FRL5RigLOD())) : nullptr;
	return TestTrue(TEXT("the shared rig is made and its purge lets go of no holder"), Shared.IsValid() && !Shared->Purge());
}

#endif
