// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3BulkByteSource.h"
#include "DNA3Image.h"
#include "DNA3ImageBulkData.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5ImageExtension.h"
#include "RL5MeshMapping.h"
#include "RL5MeshNames.h"
#include "RL5RigLogic.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Optional.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UObject/Linker.h"
#include "UObject/ObjectMacros.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#include <dna3/Filters.h>
#include <dna3/Fragment.h>
#include <dna3/Types.h>
#include <n2io/Manifest.h>
#include <n2io/PersistentId.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/riglogic/EvaluationPlan.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/types/AddressSpace.h>

#include <initializer_list>

namespace UE::RL5Module::ComposedCookTests
{
	using namespace UE::RL5Module::Tests;

	constexpr uint32 NotRead = MAX_uint32;

	// A composed character by the unit its member's objects are stored at and the LODs of the member the
	// composition pairs with the character's two, and the finest LOD of the composing asset and of the
	// member that each LOD of the character reads, NotRead where it reads none.
	struct FPairing
	{
		const TCHAR* Name;
		uint32 MemberUnit;
		n2io::UnitId MemberLODs[FComposedRig::NumLODs];
		uint32 Read[FComposedRig::NumLODs][2];
	};

	static TConstArrayView<FPairing> Pairings()
	{
		static const FPairing Table[] = {
			{TEXT("a member paired coarser than the character's LODs"), FComposedRig::MemberUnit, {3u, 4u}, {{0u, 3u}, {NotRead, NotRead}}},
			{TEXT("a member paired finer than the character's last LOD"), 0u, {0u, 0u}, {{0u, 0u}, {NotRead, 0u}}},
			{TEXT("a member stored finer than every LOD it is paired at"), 0u, {3u, 4u}, {{0u, NotRead}, {NotRead, NotRead}}},
		};
		return Table;
	}

	// The Payload of StoredLayout's range that holds the joints of the asset AssetId of ImageBytes; INDEX_NONE where the
	// inline data does or no range does.
	static int32 PayloadOfTheJoints(const FDNA3ImageBulkData& StoredLayout, TConstArrayView<uint8> ImageBytes, uint32 AssetId)
	{
		for (const FUnitExtent& Extent : ExtentsOf(ImageBytes))
		{
			if (Extent.Entry.type == dna3::units::jointIdTable && static_cast<uint32>(Extent.Entry.assetId) == AssetId)
			{
				const TOptional<FDNA3FoundRange> Found = StoredLayout.FindRange(Extent.Offset);
				const FDNA3StoredRange* Range = Found.IsSet() ? Found->Range : nullptr;
				return Range != nullptr ? Range->Payload : INDEX_NONE;
			}
		}
		return INDEX_NONE;
	}

	// Whether Loaded, a cooked package's layout of ImageBytes, is Expected range for range, its payloads of Expected's
	// lengths, its inline data byte for byte, and leaves out exactly the units a cook for a game at Level does not keep:
	// below Everything some unit.
	bool IsTheLayoutAt(EDNA3CookedContent Level, const FDNA3ImageBulkData& Loaded, const FDNA3ImageBulkData& Expected, TConstArrayView<uint8> ImageBytes)
	{
		const TConstArrayView<FDNA3StoredRange> Ranges = Loaded.GetRanges();
		const TConstArrayView<FDNA3StoredRange> ExpectedRanges = Expected.GetRanges();
		bool bAsExpected = Loaded.GetImageSize() == ImageBytes.Num() && Expected.GetImageSize() == ImageBytes.Num() && Ranges.Num() == ExpectedRanges.Num()
			&& Loaded.GetNumPayloads() == Expected.GetNumPayloads() && HoldSameBytes(Loaded.GetInlineData(), Expected.GetInlineData());
		for (int32 Index = 0; bAsExpected && Index < Ranges.Num(); ++Index)
		{
			bAsExpected = Ranges[Index].ImageOffset == ExpectedRanges[Index].ImageOffset && Ranges[Index].PayloadOffset == ExpectedRanges[Index].PayloadOffset
				&& Ranges[Index].Payload == ExpectedRanges[Index].Payload;
		}
		for (int32 Payload = 0; bAsExpected && Payload < Loaded.GetNumPayloads(); ++Payload)
		{
			bAsExpected = Loaded.GetPayload(Payload).GetBulkDataSize() == Expected.GetPayload(Payload).GetBulkDataSize();
		}
		bool bLeavesSomeOut = false;
		for (const FUnitExtent& Extent : ExtentsOf(ImageBytes))
		{
			const TOptional<FDNA3FoundRange> Found = Loaded.FindRange(Extent.Offset);
			const bool bLeftOut = Found.IsSet() && Found->Range->Payload == FDNA3StoredRange::NoBytes;
			bAsExpected = bAsExpected && Found.IsSet() && Found->Size >= static_cast<uint64>(Extent.Entry.size) && bLeftOut == !IsKeptAt(Level, Extent.Entry);
			bLeavesSomeOut = bLeavesSomeOut || bLeftOut;
		}
		return bAsExpected && bLeavesSomeOut == (Level != EDNA3CookedContent::Everything);
	}

	// The names of the two scratch packages of a cook under the folder Scratch of the project's content:
	// the valid one, then the one whose stored image starts with a broken header.
	static TArray<FString> ScratchPackages(const FString& Scratch)
	{
		return {FString::Printf(TEXT("/Game/%s/Composed"), *Scratch), FString::Printf(TEXT("/Game/%sInvalid/Composed"), *Scratch)};
	}
}

// A composed asset through a cook's save, whatever its composition pairs. The cook's save creates the stored layout of the image -
// a payload a LOD of the member's longer axis - and stores the composition with it. Loaded in an editor the
// cooked asset hands out the whole image, byte for byte the one that was cooked; loaded as a game loads it,
// a streamed image holding the five inline units, the composition's table among them, and no other ahead of the rig's one fetch, and those
// alone behind the rig.
// Either way it names the composition, describes each fragment under its own DNA3 asset, and its shared
// rig has the composing asset's LODs and evaluates at each, bit for bit by object id over the objects some LOD
// evaluates, as the shared rig of the asset that was cooked - which evaluates as the library's own rig under the
// composition.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetACookedComposedAssetEvaluatesAsTheOneThatWasCooked,
	"RigLogic5.DNA3.Asset.ACookedComposedAssetEvaluatesAsTheOneThatWasCooked",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetACookedComposedAssetEvaluatesAsTheOneThatWasCooked::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedCookTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs are there"), Rigs))
	{
		return false;
	}
	for (const FPairing& Pairing : Pairings())
	{
		const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, Pairing.MemberUnit, Pairing.MemberLODs);
		if (!Whole.Image.IsValid())
		{
			return false;
		}
		const TArray<uint8> Bytes(Whole.Image->GetBytes());
		UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		TArray<uint8> Cooked;
		bool bCooked = false;
		{
			// The source units alone: the layout of the image as it was authored, byte for byte.
			const FSetByCode SourceUnits(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
			bCooked = Source->Import(Whole.Image.ToSharedRef(), Whole.Composition) && CookSave(*Source, Cooked);
		}
		if (!TestTrue(*FString::Printf(TEXT("%s: an asset takes the character and a cook saves it"), Pairing.Name), bCooked))
		{
			return false;
		}
		const TSharedPtr<FRL5SharedRig> Uncooked = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Source).Rig;
		if (!TestTrue(*FString::Printf(TEXT("%s: the shared rig of the asset that was cooked is created"), Pairing.Name), Uncooked.IsValid()))
		{
			return false;
		}
		const TArray<TArray<float>> Expected = EvaluatedAtEachLOD(Uncooked->GetRigLogic());
		const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(Whole.Image->TryLock(), Whole.Composition, Uncooked->GetRigLogic());
		TestTrue(*FString::Printf(TEXT("%s: it evaluates at each LOD, bit for bit, as the library's own rig under the composition"), Pairing.Name),
			LibraryRig && AreTheSameAtEachLOD(Expected, EvaluatedAtEachLOD(*LibraryRig, Uncooked->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))));
		// The authored rigs some LOD of the character evaluates: the composing asset's, and the member's where a LOD reads it.
		bool bTheMemberIsRead = false;
		for (const uint32 (&AtLOD)[2] : Pairing.Read)
		{
			bTheMemberIsRead |= AtLOD[1] != NotRead;
		}
		const TConstArrayView<FAuthoredRig> Evaluated(Whole.Rigs, bTheMemberIsRead ? 2 : 1);

		UDNA3Asset* InAnEditor = LoadFrom(Cooked, true);
		const TSharedRef<const FDNA3ImageBulkData> EditorBulkData = FDNA3AssetTestSeam::GetBulkData(*InAnEditor);
		TestTrue(*FString::Printf(TEXT("%s: in an editor the cooked asset keeps no stored pieces"), Pairing.Name),
			EditorBulkData->GetImageSize() == 0 && EditorBulkData->GetNumPayloads() == 0);
		const TSharedPtr<const FDNA3Image> WholeAgain = InAnEditor->GetImage();
		TestTrue(*FString::Printf(TEXT("%s: in an editor it hands out the whole image, byte for byte the one that was cooked"), Pairing.Name),
			WholeAgain.IsValid() && !WholeAgain->IsStreamed() && HoldSameBytes(WholeAgain->GetBytes(), Bytes));
		TestHoldsTheComposedCharacter(*this, *FString::Printf(TEXT("%s, cooked and loaded in an editor"), Pairing.Name), *InAnEditor, Whole.Composition, Uncooked->GetRigLogic(), Evaluated);
		{
			const FStreamInEditor AsAGame;
			UDNA3Asset* InAGame = LoadFrom(Cooked, true);
			const TSharedPtr<const FDNA3Image> Streamed = InAGame->GetImage();
			if (!TestTrue(*FString::Printf(TEXT("%s: as a game loads it, the cooked asset hands out a streamed image"), Pairing.Name), AsAGame.Variable != nullptr && Streamed.IsValid() && Streamed->IsStreamed()))
			{
				return false;
			}
			const TSharedRef<const FDNA3ImageBulkData> BulkData = FDNA3AssetTestSeam::GetBulkData(*InAGame);
			TestTrue(*FString::Printf(TEXT("%s: the cooked asset stores the image's stored layout: a payload a LOD of the member's longer axis, the image's length"), Pairing.Name),
				BulkData->GetImageSize() == Bytes.Num() && BulkData->GetNumPayloads() == static_cast<int32>(FComposedRig::NumMemberLODs));
			bool bHoldsTheInlineUnitsAlone = false;
			{
				const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedStreamed = Streamed->TryLock();
				bHoldsTheInlineUnitsAlone = !Streamed->HasFetchInFlight() && HoldsTheInlineUnitsAlone(LockedStreamed) && NumWithStatus(UnitsOf(LockedStreamed), n2io::UnitStatus::Ready) == 5;
			}
			TestTrue(*FString::Printf(TEXT("%s: its load leaves no fetch in flight and holds the five inline units, two a fragment and the composition's table, and no other"), Pairing.Name), bHoldsTheInlineUnitsAlone);
			TestHoldsTheComposedCharacter(*this, *FString::Printf(TEXT("%s, cooked and loaded as a game loads it"), Pairing.Name), *InAGame, Whole.Composition, Uncooked->GetRigLogic(), Evaluated);
			const TArray<FUnitState> Units = UnitsOf(Streamed->TryLock());
			TestTrue(*FString::Printf(TEXT("%s: behind the rig every unit of both assets past the inline data is unloaded again"), Pairing.Name),
				HoldsTheInlineUnitsAlone(Streamed->TryLock()) && NumWithStatus(Units, n2io::UnitStatus::Ready) == 5);
			InAGame->MarkAsGarbage();
		}
		InAnEditor->MarkAsGarbage();
		Source->MarkAsGarbage();
	}
	return true;
}

// The cook's stored layout of a composed image, against what the character reads. The stored layout holds a payload a LOD of
// the member's longer axis and, put together, is the image byte for byte: it drops no unit of either
// asset. The joints of an asset lie in the payload of the LOD of that asset's own axis they are stored at -
// the composing asset's at its LOD 0, the member's at its LOD u - whatever the composition pairs. What a
// LOD of the character reads of an asset is the finest LOD
// of it that a step of the library's rig under the composition names there. So, pairing by pairing: a
// member paired coarser than the character's LODs is read at the character's LOD 0 at its LOD 3 and at
// the character's LOD 1 not at all; a member paired finer than the character's last LOD is read at that
// LOD 1 at its LOD 0, from the payload of its LOD 0; a member stored finer than every LOD it is paired at
// is read at no LOD of the character. A fetch through the filter of the character's LODs k to the last
// brings the member's joints exactly where they are stored at LOD k or past it: in the second pairing it
// leaves unfetched what the character's LOD 1 reads. The bytes of the member's units stored at a LOD finer
// than the first LOD the composition pairs are reported.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAStoredLayoutOfAComposedImageIsByEachFragmentsOwnLODs,
	"RigLogic5.DNA3.Asset.AStoredLayoutOfAComposedImageIsByEachFragmentsOwnLODsWhateverItsCompositionPairs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAStoredLayoutOfAComposedImageIsByEachFragmentsOwnLODs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedCookTests;

	constexpr int32 NumLODs = static_cast<int32>(FComposedRig::NumMemberLODs);
	for (const FPairing& Pairing : Pairings())
	{
		const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, Pairing.MemberUnit, Pairing.MemberLODs);
		const TSharedPtr<FDNA3ImageBulkData> StoredLayout = Whole.Image.IsValid() ? FDNA3ImageBulkData::Create(*Whole.Image) : nullptr;
		if (!TestTrue(*FString::Printf(TEXT("%s: the stored layout of the image is created"), Pairing.Name), StoredLayout.IsValid()))
		{
			return false;
		}
		const TConstArrayView<uint8> Bytes = Whole.Image->GetBytes();
		TOptional<TArray<uint8>> PutTogether;
		TestTrue(*FString::Printf(TEXT("%s: the stored layout holds a payload a LOD of the member's axis and, put together, is the image: no unit is dropped"), Pairing.Name),
			StoredLayout->GetNumPayloads() == NumLODs && (PutTogether = FDNA3AssetTestSeam::ReadWhole(StoredLayout.ToSharedRef())).IsSet() && HoldSameBytes(*PutTogether, Bytes));
		const int32 MemberPayload = PayloadOfTheJoints(*StoredLayout, Bytes, 2u);
		TestTrue(*FString::Printf(TEXT("%s: the composing asset's joints lie in the payload of its LOD 0, the member's in the payload of the LOD they are stored at"), Pairing.Name),
			PayloadOfTheJoints(*StoredLayout, Bytes, 1u) == 0 && MemberPayload == static_cast<int32>(Pairing.MemberUnit));

		FRL5Configuration UnderTheComposition;
		UnderTheComposition.Composition = Whole.Composition;
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = Whole.Image->TryLock();
		const TSharedPtr<FRL5RigLogic> Composed = ValueOrNull(FRL5RigLogic::Create(LockedWhole, UnderTheComposition));
		if (!TestTrue(*FString::Printf(TEXT("%s: the image compiles under its composition"), Pairing.Name), Composed.IsValid()))
		{
			return false;
		}
		const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(LockedWhole, Whole.Composition, *Composed);
		const rl5::EvaluationPlan* Plan = LibraryRig ? LibraryRig->plan() : nullptr;
		TArray<const dna3::Fragment*> Fragments;
		for (const dna3::Fragment* Fragment : LockedWhole->GetDNA().fragments())
		{
			Fragments.Add(Fragment);
		}
		if (Plan == nullptr)
		{
			AddError(FString::Printf(TEXT("%s: the library's rig under the composition has no plan"), Pairing.Name));
			return false;
		}
		if (!TestTrue(*FString::Printf(TEXT("%s: the library's rig has the character's LODs over the composing asset's fragment and the member's"), Pairing.Name),
			LibraryRig->lods().length() == FComposedRig::NumLODs && Fragments.Num() == 2 && static_cast<uint32>(Fragments[0]->assetId()) == 1u && static_cast<uint32>(Fragments[1]->assetId()) == 2u))
		{
			return false;
		}
		for (uint32 LOD = 0; LOD < FComposedRig::NumLODs; ++LOD)
		{
			TestTrue(*FString::Printf(TEXT("%s: the character's LOD %u reads the composing asset and the member at the LODs stated"), Pairing.Name, LOD),
				FinestEvaluatedLOD(*Plan, LOD, *Fragments[0]) == Pairing.Read[LOD][0] && FinestEvaluatedLOD(*Plan, LOD, *Fragments[1]) == Pairing.Read[LOD][1]);

			// The payloads from the character's LOD on, as one filter over every fragment fetches them.
			const TSharedPtr<FDNA3Image> Streamed = FDNA3ImageTestSeam::Load(StoredLayout->GetFirstInlineRange(), MakeUnique<FDNA3BulkByteSource>(StoredLayout.ToSharedRef())).Image;
			const dna3::filters::LODFilter FromTheCharactersLOD(LOD, static_cast<uint32>(NumLODs - 1), nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
			// The stored layout's payloads are in memory: the reads land inside the Fetch.
			FDNA3ImageLock<UE::DNA3Module::FMutableResidency> LockedStreamed = Streamed.IsValid() ? Streamed->TryLockToFetch() : FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
			const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
			const bool bTheInlineUnits = FetchTheInlineUnits(LockedStreamed);
			if (bTheInlineUnits)
			{
				LockedStreamed.ExpectFetch(Fetched).Fetch(&FromTheCharactersLOD, Fetched);
			}
			const bool bFetched = bTheInlineUnits && Fetched.IsCompleted() && LockedStreamed.Commit() == n2io::ReadResult::Status::Done;
			bool bHoldsTheMembersJoints = false;
			if (bFetched)
			{
				for (const FUnitState& Unit : UnitsOf(LockedStreamed))
				{
					bHoldsTheMembersJoints |= static_cast<uint32>(Unit.AssetId) == 2u && Unit.Type == dna3::units::jointIdTable && Unit.Status == n2io::UnitStatus::Ready;
				}
			}
			TestTrue(*FString::Printf(TEXT("%s: a fetch through the filter of the character's LODs %u to the last brings the member's joints where they are stored at LOD %u or past it, and not otherwise"), Pairing.Name, LOD, LOD),
				bFetched && bHoldsTheMembersJoints == (MemberPayload >= static_cast<int32>(LOD)));
		}

		int64 NumBytes = 0;
		for (const FUnitExtent& Extent : ExtentsOf(Bytes))
		{
			if (static_cast<uint32>(Extent.Entry.assetId) == 2u && !FDNA3ImageTestSeam::IsInlineUnit(Extent.Entry.type) && LODOf(Extent.Entry, LockedWhole->GetDNA(), NumLODs) < static_cast<int32>(Pairing.MemberLODs[0]))
			{
				NumBytes += static_cast<int64>(Extent.Entry.size);
			}
		}
		AddInfo(FString::Printf(TEXT("%s: %lld of the image's %d bytes are units of the member stored at a LOD finer than the first LOD the composition pairs"), Pairing.Name, NumBytes, Bytes.Num()));
	}
	return true;
}

// The mesh of a composed character carries one names record over every member: a cook's save of its DNA3 user data
// writes the record a cooked load hands out, the mesh's under the key a game takes under the composition, mapping it at
// every first LOD as Resolve does, with joints on the composing asset's bones and on the member's. The same record under
// no composition is refused.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookAComposedCharactersMeshCarriesOneRecordOverEveryMember,
	"RigLogic5.DNA3.Cook.AComposedCharactersMeshCarriesOneNamesRecordOverEveryMember",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookAComposedCharactersMeshCarriesOneRecordOverEveryMember::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedCookTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	if (!Whole.Image.IsValid())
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
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	if (!TestNotNull(TEXT("the mesh's DNA3 user data"), UserData))
	{
		return false;
	}
	TArray<uint8> Saved;
	const bool bSaved = CookSave(*UserData, Saved);
	const TOptional<TSharedPtr<const TArray<uint8>>> Carried = CookedMeshDataLoadedFrom(Saved, Fixture.Mesh.Get());
	const TSharedPtr<const FRL5MeshNames> Parsed = bSaved && Carried.IsSet() && Carried.GetValue().IsValid() ? ParsedNamesRecordOf(*Carried.GetValue(), *Fixture.Asset, *Fixture.Mesh) : nullptr;
	if (!TestTrue(TEXT("the cooked load hands out the mesh's record under the composition, which maps it at every first LOD as Resolve does"), Parsed.IsValid()))
	{
		return false;
	}
	const bool bOnTheComposingAssetsBones = Parsed->Joints.ContainsByPredicate([](const FRL5MeshNames::FJoint& Joint)
	{
		return Joint.Bone >= 0 && Joint.Bone < FAuthoredRig::NumJoints;
	});
	const bool bOnTheMembersBones = Parsed->Joints.ContainsByPredicate([](const FRL5MeshNames::FJoint& Joint)
	{
		return Joint.Bone >= FAuthoredRig::NumJoints;
	});
	TestTrue(TEXT("its joints lie on the composing asset's bones and on the member's"), bOnTheComposingAssetsBones && bOnTheMembersBones);
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Whole.Image->TryLock();
	const TOptional<uint64> UnderNone = UE::RL5Module::Private::RigNamesDigestOf(Locked, n2io::PersistentId(), FComposedRig::NumLODs);
	if (!TestTrue(TEXT("the image's names are keyed under no composition"), UnderNone.IsSet()))
	{
		return false;
	}
	const FRL5RecordVerdict UnderNoComposition = FRL5MeshNames::FromCooked(*Carried.GetValue(), UnderNone.GetValue(), *FRL5MeshCapture::Read(*Fixture.Mesh), FComposedRig::NumLODs);
	return TestTrue(TEXT("under no composition the record is refused by its rig key"), UnderNoComposition.HasError() && UnderNoComposition.GetError() == ERL5RecordRefusal::RigKey);
}

// The scratch packages a cook is pointed at, which the import commandlet cannot make: an asset holding a
// composed character saved into the folder of the project's content RL5_TEST_COOK_SAVE names, and the same
// asset, the first eight bytes of its stored image overwritten, into the folder of that name followed by
// "Invalid". A folder that is there already is another's: nothing is saved. The cook's script removes both
// folders, and so does the test that loads what the cook made of the first.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookAComposedAssetIsSavedForACook,
	"RigLogic5.DNA3.Cook.AComposedAssetIsSavedForACook",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookAComposedAssetIsSavedForACook::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedCookTests;

	const FString Scratch = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_COOK_SAVE"));
	if (Scratch.IsEmpty())
	{
		AddWarning(TEXT("skipped: RL5_TEST_COOK_SAVE names the folder of the project's content the scratch packages of a cook are saved into"));
		return true;
	}
	const TArray<FString> Packages = ScratchPackages(Scratch);
	for (const FString& Package : Packages)
	{
		const FString Folder = FPaths::GetPath(FPackageName::LongPackageNameToFilename(Package, FPackageName::GetAssetPackageExtension()));
		if (!TestFalse(*FString::Printf(TEXT("the scratch folder %s is not there yet"), *Folder), IFileManager::Get().DirectoryExists(*Folder)))
		{
			return false;
		}
	}
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	if (!Whole.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Whole.Image->GetBytes());
	const bool bValid = FStoredAsset::Save(*this, Packages[0], TEXT("Composed"), Bytes, [](UDNA3Asset&) {}, [](TArrayView<uint8>) {}, Whole.Composition);
	const bool bInvalid = FStoredAsset::Save(*this, Packages[1], TEXT("Composed"), Bytes, [](UDNA3Asset&) {}, BreakTheHeader, Whole.Composition);
	return bValid && bInvalid;
}

// A cooked package against the uncooked one. RL5_TEST_COOKED names the package file a cook made of the asset
// the test above saved under RL5_TEST_COOK_SAVE. The uncooked package stores the image's stored layout as a cook's does,
// and loads with the image whole, byte for byte the authored one; its asset's shared rig evaluates as the
// library's own rig under the composition. The cooked one is a cook's for a game at the default cooked content, Runtime: the
// stored layout FDNA3ImageBulkData::Create makes at that level of the image the image extension cooks of the authored one
// for the running platform - the source units beside the compiled units -, a payload a LOD of the member's longer axis,
// every unit no rig reads left out with no bytes. Loaded in an editor or as a game loads it, it hands out a streamed image
// holding the inline units, the composition's table among them, ahead of the fetch from the cooked
// package's payloads and again behind the rig. Either way it names the composition, describes each fragment under
// its own DNA3 asset, and its shared rig evaluates at each LOD of the character, bit for bit by object id, as the
// uncooked asset's. The two scratch packages - each the file the test above saved - are removed with the
// folders it made, also where an assertion on the way has failed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACookedComposedAssetEvaluatesAsTheUncookedOne,
	"RigLogic5.DNA3.Cook.ACookedComposedAssetEvaluatesAsTheUncookedOne",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACookedComposedAssetEvaluatesAsTheUncookedOne::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedCookTests;

	const FString Scratch = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_COOK_SAVE"));
	const FString CookedFile = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_COOKED"));
	if (Scratch.IsEmpty() || CookedFile.IsEmpty())
	{
		AddWarning(TEXT("skipped: RL5_TEST_COOKED names the package file a cook made of the asset saved under RL5_TEST_COOK_SAVE"));
		return true;
	}
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!Whole.Image.IsValid() || !TestNotNull(TEXT("the shared rigs are there"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Whole.Image->GetBytes());
	const TArray<FString> Packages = ScratchPackages(Scratch);
	// Where the extension cooks nothing for the platform, the cook stores the authored image.
	const FDNA3CookedImage CookedImage = FRL5ImageExtension().CookImage(*Whole.Image, Whole.Composition, GetTargetPlatformManagerRef().GetRunningTargetPlatform());
	const TArray<uint8> CookedBytes = CookedImage.Status == EDNA3CookStatus::Cooked ? CookedImage.Bytes : Bytes;

	// Each scratch file is the one the save made: it holds the authored image's stored layout, the second with its header broken.
	bool bTheSavedFiles = true;
	for (int32 Index = 0; Index < Packages.Num(); ++Index)
	{
		TArray<uint8> File;
		bTheSavedFiles &= FFileHelper::LoadFileToArray(File, *FPackageName::LongPackageNameToFilename(Packages[Index], FPackageName::GetAssetPackageExtension()))
			&& (Index == 0 ? HoldsStoredLayout(File, Bytes, [](TArrayView<uint8>) {}) : HoldsStoredLayout(File, Bytes, BreakTheHeader));
	}
	if (!TestTrue(TEXT("the two scratch packages are the files the save made: each holds the authored image, the second with its header broken"), bTheSavedFiles))
	{
		return false;
	}

	UPackage* UncookedPackage = LoadPackage(nullptr, *Packages[0], LOAD_None);
	UDNA3Asset* Uncooked = UncookedPackage != nullptr ? FindObject<UDNA3Asset>(UncookedPackage, TEXT("Composed")) : nullptr;
	const TSharedPtr<const FDNA3Image> UncookedImage = Uncooked != nullptr ? Uncooked->GetImage() : nullptr;
	const TSharedPtr<FRL5SharedRig> UncookedRig = Uncooked != nullptr ? FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Uncooked).Rig : nullptr;
	if (TestTrue(TEXT("the uncooked package loads with its asset, which keeps no stored pieces, hands out the whole image byte for byte the authored one, and has its shared rig"),
		Uncooked != nullptr && FDNA3AssetTestSeam::GetBulkData(*Uncooked)->GetImageSize() == 0 && UncookedImage.IsValid() && !UncookedImage->IsStreamed() && HoldSameBytes(UncookedImage->GetBytes(), Bytes) && UncookedRig.IsValid()))
	{
		const TArray<TArray<float>> Expected = EvaluatedAtEachLOD(UncookedRig->GetRigLogic());
		const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(Whole.Image->TryLock(), Whole.Composition, UncookedRig->GetRigLogic());
		TestTrue(TEXT("the uncooked asset's shared rig evaluates at each LOD, bit for bit, as the library's own rig under the composition"),
			LibraryRig && AreTheSameAtEachLOD(Expected, EvaluatedAtEachLOD(*LibraryRig, UncookedRig->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))));

		// The cook is a game's and the saved asset keeps the default cooked content, Runtime, on every platform: the package
		// stores the layout FDNA3ImageBulkData::Create makes of the cooked image at Runtime, which leaves out units no rig reads.
		const TSharedPtr<FDNA3Image> CookedWhole = FDNA3ImageTestSeam::Load(TArray<uint8>(CookedBytes)).Image;
		const TSharedPtr<FDNA3ImageBulkData> RuntimeLayout = CookedWhole.IsValid() ? FDNA3ImageBulkData::Create(*CookedWhole, EDNA3CookedContent::Runtime) : nullptr;
		TestTrue(TEXT("the cooked image's stored layout at Runtime is created"), RuntimeLayout.IsValid());
		const FString CookedDirectory = FPaths::GetPath(CookedFile) + TEXT("/");
		const FString CookedName = FPaths::GetBaseFilename(CookedFile);
		const FSetByCode CookedDataAllowed(TEXT("cook.AllowCookedDataInEditorBuilds"), 1);
		TestNotNull(TEXT("the console variable cook.AllowCookedDataInEditorBuilds"), CookedDataAllowed.Variable);
		// The engine's line for a cook's package under an editor's linker, once a load.
		AddExpectedErrorPlain(TEXT("Asset has been saved with empty engine version"), EAutomationExpectedErrorFlags::Contains, 2);
		static const TCHAR* const Roots[2] = {TEXT("/RL5CookedInAnEditor/"), TEXT("/RL5CookedAsAGame/")};
		for (int32 Load = 0; Load < 2; ++Load)
		{
			const bool bAsAGame = Load == 1;
			const TCHAR* How = bAsAGame ? TEXT("the cooked package loaded as a game loads it") : TEXT("the cooked package loaded in an editor");
			TOptional<FStreamInEditor> AsAGame;
			if (bAsAGame)
			{
				AsAGame.Emplace();
			}
			FPackageName::RegisterMountPoint(Roots[Load], CookedDirectory);
			UPackage* CookedPackage = LoadPackage(nullptr, *(FString(Roots[Load]) + CookedName), LOAD_None);
			UDNA3Asset* Cooked = CookedPackage != nullptr ? FindObject<UDNA3Asset>(CookedPackage, *CookedName) : nullptr;
			if (TestNotNull(*FString::Printf(TEXT("%s: it loads with its asset"), How), Cooked) && CookedPackage != nullptr)
			{
				// An editor, too, keeps the stored pieces of a package that leaves units out and streams it.
				const TSharedRef<const FDNA3ImageBulkData> BulkData = FDNA3AssetTestSeam::GetBulkData(*Cooked);
				TestTrue(*FString::Printf(TEXT("%s: it is a cook's, and stores the cooked image's stored layout at Runtime - range for range, its payloads a LOD of the member's longer axis, the cooked image's length - every unit a game does not read left out, some unit among them, every other held"), How),
					CookedPackage->HasAnyPackageFlags(PKG_FilterEditorOnly) && RuntimeLayout.IsValid() && BulkData->GetNumPayloads() == static_cast<int32>(FComposedRig::NumMemberLODs)
					&& IsTheLayoutAt(EDNA3CookedContent::Runtime, *BulkData, *RuntimeLayout, CookedBytes));
				const TSharedPtr<const FDNA3Image> Image = Cooked->GetImage();
				if (TestTrue(*FString::Printf(TEXT("%s: it hands out its image"), How), Image.IsValid()))
				{
					TestTrue(*FString::Printf(TEXT("%s: the image streamed, its load leaving no fetch in flight and holding the inline units and no other"), How),
						Image->IsStreamed() && !Image->HasFetchInFlight() && HoldsTheInlineUnitsAlone(Image->TryLock()));
					TestHoldsTheComposedCharacter(*this, How, *Cooked, Whole.Composition, UncookedRig->GetRigLogic(), TConstArrayView<FAuthoredRig>(Whole.Rigs, 2));
					TestTrue(*FString::Printf(TEXT("%s: behind its rig every unit of both assets past the inline data is unloaded again"), How),
						HoldsTheInlineUnitsAlone(Image->TryLock()));
				}
			}
			if (CookedPackage != nullptr)
			{
				ResetLoaders(CookedPackage);
			}
			FPackageName::UnRegisterMountPoint(Roots[Load], CookedDirectory);
		}
	}

	// The loaded package's loader holds its file open.
	if (UncookedPackage != nullptr)
	{
		ResetLoaders(UncookedPackage);
	}
	bool bRemoved = true;
	for (const FString& Package : Packages)
	{
		const FString Filename = FPackageName::LongPackageNameToFilename(Package, FPackageName::GetAssetPackageExtension());
		bRemoved &= IFileManager::Get().Delete(*Filename, true, false, true) && IFileManager::Get().DeleteDirectory(*FPaths::GetPath(Filename), true, false);
	}
	TestTrue(TEXT("the two scratch packages and the folders the save made are removed"), bRemoved);
	return true;
}

// A composed character cooked under Compiled, for a game's target at the default cooked content, Runtime (some unit left
// out), and for the editor's target (none left out), read back as a game reads it. Under every run-time instruction set
// its rig restores every unit it holds from its compiled unit, none refused, none from source, no warning: at its own
// layout (16 rows under AVX) as cooked, at another (8 rows under AVX; 16 under SSE, under Scalar, and under AVX-512 where
// the machine runs it) its Joints units adapted, exactly the package's compiled Joints units, reported in one Log line. Either
// rig evaluates at each LOD, bit for bit by object id, as the rig made from the uncooked image under the configuration
// the package carries. The layout and the sets are named by the per-platform settings: the case asks of the machine AVX,
// and AVX-512 for its one case. The character's Linear groups of three rows AVX lays at 8 rows; 16 rows under SSE run
// again over a character whose Linear groups of seven rows AVX lays at 16.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsACookedComposedAssetRestoresUnderEverySet,
	"RigLogic5.RL5.CompiledUnits.ACookedComposedAssetRestoresItsCompiledUnitsUnderEveryGamesInstructionSetAdaptedWhereTheLayoutIsAnothers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsACookedComposedAssetRestoresUnderEverySet::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedCookTests;

	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	const FComposedRig Tall = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, FComposedRig::MemberUnit, FComposedRig::MemberLODs, nullptr,
		TConstArrayView<n2io::UnitId>(), AuthorTallLinearGroup);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	if (!Whole.Image.IsValid() || !Tall.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("the running platform's target"), Running)
		|| !TestNotNull(TEXT("a game's target of the running platform"), Game))
	{
		return false;
	}
	const auto RunsOnThisMachine = [&Whole, Running](ERL5InstructionSet Set)
	{
		FRL5Configuration Under = FRL5Configuration(Whole.Composition, Running);
		Under.InstructionSet = Set;
		const TSharedPtr<FRL5RigLogic> Made = ValueOrNull(FRL5RigLogic::Create(Whole.Image->TryLock(), Under));
		return Made.IsValid() && Made->GetLibraryRig().configuration().active().instructionSet == static_cast<rl5::InstructionSet>(Set);
	};
	if (!RunsOnThisMachine(ERL5InstructionSet::AVX))
	{
		AddInfo(TEXT("this machine does not run AVX: the case is not run"));
		return true;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	// The editor's target and the game's are of one platform: one name sets both.
	const FName PlatformName(*Game->IniPlatformName());
	const FSetByCode Representation(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Compiled"));
	const FNoPruning NoPruning;
	const auto RunsUnder = [this, Rigs, Settings, PlatformName, &Tall](const FComposedRig& Of, const TCHAR* Group, const ITargetPlatform* Target, bool bForAGame, ERL5CookedJointsLayout Layout,
		ERL5InstructionSet Set)
	{
		Settings->JointsLayout = FPerPlatformRL5JointsLayout();
		Settings->JointsLayout.PerPlatform.Add(PlatformName, static_cast<int32>(Layout));
		Settings->InstructionSet = FPerPlatformRL5InstructionSet();
		Settings->InstructionSet.PerPlatform.Add(PlatformName, static_cast<int32>(Set));
		// The test's own word for the set whose layout a cook lays, spelled apart from the settings' (16 rows AVX's, 8 SSE's).
		const ERL5InstructionSet Laying = Layout == ERL5CookedJointsLayout::EightRows ? ERL5InstructionSet::SSE : ERL5InstructionSet::AVX;
		const bool bAdapted = Laying != Set;
		const UEnum& Sets = *StaticEnum<ERL5InstructionSet>();
		const FString What = FString::Printf(TEXT("%s, cooked for %s, %s laid, run under %s"), Group, bForAGame ? TEXT("a game at Runtime") : TEXT("the editor"),
			*Sets.GetNameStringByValue(static_cast<int64>(Laying)), *Sets.GetNameStringByValue(static_cast<int64>(Set)));
		UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		TArray<uint8> Cooked;
		const bool bCooked = Source->Import(Of.Image.ToSharedRef(), Of.Composition) && CookSave(*Source, Cooked, Target);
		Source->MarkAsGarbage();
		if (!TestTrue(*FString::Printf(TEXT("%s: an asset takes the character and a cook saves it"), *What), bCooked))
		{
			return;
		}
		const FStreamInEditor AsAGame;
		UDNA3Asset* InAGame = LoadFrom(Cooked, true);
		const TSharedRef<const FDNA3ImageBulkData> BulkData = FDNA3AssetTestSeam::GetBulkData(*InAGame);
		bool bLeavesSomeOut = false;
		for (const FDNA3StoredRange& Range : BulkData->GetRanges())
		{
			bLeavesSomeOut = bLeavesSomeOut || Range.Payload == FDNA3StoredRange::NoBytes;
		}
		TestEqual(*FString::Printf(TEXT("%s: the package leaves some unit out exactly where it is a game's at Runtime"), *What), bLeavesSomeOut, bForAGame);
		const TOptional<FRL5Configuration> Carried = FRL5Configuration::OfAsset(*InAGame, nullptr);
		if (!TestTrue(*FString::Printf(TEXT("%s: the package carries the set and names the composition"), *What),
			Carried.IsSet() && Carried->InstructionSet == Set && Carried->Composition == Of.Composition))
		{
			InAGame->MarkAsGarbage();
			return;
		}
		const FLoggedLines FromSource(TEXT(" units compile from source: "));
		const FLoggedLines Adapted(TEXT(" of its restored units are adapted to "));
		const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *InAGame);
		const TSharedPtr<FRL5RigLogic> Uncooked = ValueOrNull(FRL5RigLogic::Create(Of.Image->TryLock(), *Carried));
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*InAGame);
		if (TestTrue(*FString::Printf(TEXT("%s: the game's rig and the uncooked image's are made"), *What), Taken.Rig.IsValid() && Uncooked.IsValid() && Residency.IsValid()))
		{
			const rl5::Stats Stats = Taken.Rig->GetRigLogic().GetStats();
			const uint32 NumJointsUnits = NumUnitsOf(InAGame->GetImage()->TryLock(), {CompiledJointsUnitType(), CompiledJointsSingletonUnitType()});
			TestTrue(*FString::Printf(TEXT("%s: of %u units %u restored, %u adapted of %u Joints units, %u refused"), *What, Stats.numUnits, Stats.numRestoredUnits,
				Stats.numAdaptedUnits, NumJointsUnits, Stats.numRefusedUnits),
				Stats.numUnits > 0u && Stats.numRestoredUnits == Stats.numUnits && Stats.numRefusedUnits == 0u && Stats.numBlockLayoutUnits == 0u && NumJointsUnits > 0u
				&& Stats.numAdaptedUnits == (bAdapted ? NumJointsUnits : 0u));
			const FString AdaptedLine = FString::Printf(TEXT(": %u of its restored units are adapted to %s in "), NumJointsUnits, *Sets.GetNameStringByValue(static_cast<int64>(Set)));
			TestTrue(*FString::Printf(TEXT("%s: no warning line of units from source, and %d Log line(s) of adapted units, each holding '%s'"), *What, Adapted.Lines.Num(), *AdaptedLine),
				FromSource.Lines.IsEmpty() && Adapted.Lines.Num() == (bAdapted ? 1 : 0) && (Adapted.Lines.IsEmpty() || Adapted.Lines[0].Contains(AdaptedLine)));
			const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
			TestTrue(*FString::Printf(TEXT("%s: the step record holds the rig's numbers and no fallback to source"), *What),
				Record.NumRestoredUnits == Stats.numRestoredUnits && Record.NumRefusedUnits == Stats.numRefusedUnits && Record.NumAdaptedUnits == Stats.numAdaptedUnits
				&& Record.NumSourceFallbacks == 0u);
			if (&Of == &Tall)
			{
				TestTrue(*FString::Printf(TEXT("%s: the rig's outputs hold the four rows each rig's group adds"), *What),
					HoldsTheTallLinearRowsAt(Taken.Rig->GetRigLogic(), TConstArrayView<FAuthoredRig>(Of.Rigs, 2), 0u));
			}
			bool bSame = Taken.Rig->GetRigLogic().GetLibraryRig().lods().length() == FComposedRig::NumLODs && Uncooked->GetLibraryRig().lods().length() == FComposedRig::NumLODs;
			for (uint32 LOD = 0; bSame && LOD < FComposedRig::NumLODs; ++LOD)
			{
				bSame = AreTheSameOutputsByIdAt(Taken.Rig->GetRigLogic(), *Uncooked, TConstArrayView<FAuthoredRig>(Of.Rigs, 2), LOD);
			}
			TestTrue(*FString::Printf(TEXT("%s: the rig evaluates at each LOD, bit for bit by object id, as the uncooked image's under %s"), *What,
				*Sets.GetNameStringByValue(static_cast<int64>(Set))), bSame);
		}
		InAGame->MarkAsGarbage();
	};
	const bool bAVX512 = RunsOnThisMachine(ERL5InstructionSet::AVX512);
	if (!bAVX512)
	{
		AddInfo(TEXT("this machine does not run AVX-512: 16 rows under it are not run"));
	}
	for (const bool bForAGame : {true, false})
	{
		const ITargetPlatform* Target = bForAGame ? Game : Running;
		const TCHAR* const Three = TEXT("three Linear rows a group");
		RunsUnder(Whole, Three, Target, bForAGame, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::AVX);
		RunsUnder(Whole, Three, Target, bForAGame, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::SSE);
		RunsUnder(Tall, TEXT("seven Linear rows a group"), Target, bForAGame, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::SSE);
		RunsUnder(Whole, Three, Target, bForAGame, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::Scalar);
		RunsUnder(Whole, Three, Target, bForAGame, ERL5CookedJointsLayout::EightRows, ERL5InstructionSet::AVX);
		if (bAVX512)
		{
			RunsUnder(Whole, Three, Target, bForAGame, ERL5CookedJointsLayout::SixteenRows, ERL5InstructionSet::AVX512);
		}
	}
	Settings->InstructionSet = InstructionSetWas;
	Settings->JointsLayout = LayoutWas;
	return true;
}

// A composed character whose member is stored finer than every LOD it is paired at, cooked under Compiled for a game at
// Compiled units only and at Runtime, 16 rows laid and run under AVX: each save passes, and its rig, read as a game reads
// it, restores every unit, none refused, none compiled from source, no fallback to source, in the units of the rig of the same
// character cooked under Source, reads its names, though a Compiled units only cook keeps no bytes of the member's, and
// evaluates at each LOD, bit for bit by object id over the rigs some LOD reads, as that rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsACookedComposedAssetWhoseMemberNoLODReadsRestoresEveryUnit,
	"RigLogic5.RL5.CompiledUnits.ACookedComposedAssetWhoseMemberIsStoredFinerThanEveryLODItIsPairedAtRestoresEveryUnitAtCompiledUnitsOnlyAndAtRuntime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsACookedComposedAssetWhoseMemberNoLODReadsRestoresEveryUnit::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedCookTests;

	const FPairing& Pairing = Pairings()[2];
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, Pairing.MemberUnit, Pairing.MemberLODs);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	if (!Whole.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("the running platform's target"), Running)
		|| !TestNotNull(TEXT("a game's target of the running platform"), Game))
	{
		return false;
	}
	FRL5Configuration UnderAVX = FRL5Configuration(Whole.Composition, Running);
	UnderAVX.InstructionSet = ERL5InstructionSet::AVX;
	if (UnderAVX.Resolved().InstructionSet != ERL5InstructionSet::AVX)
	{
		AddInfo(TEXT("this machine does not run AVX: the case is not run"));
		return true;
	}
	bool bTheMemberIsRead = false;
	for (const uint32 (&AtLOD)[2] : Pairing.Read)
	{
		bTheMemberIsRead |= AtLOD[1] != NotRead;
	}
	const TConstArrayView<FAuthoredRig> Evaluated(Whole.Rigs, bTheMemberIsRead ? 2 : 1);
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5InstructionSet InstructionSetWas = Settings->InstructionSet;
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	const FName PlatformName(*Game->IniPlatformName());
	Settings->JointsLayout = FPerPlatformRL5JointsLayout();
	Settings->JointsLayout.PerPlatform.Add(PlatformName, static_cast<int32>(ERL5CookedJointsLayout::SixteenRows));
	Settings->InstructionSet = FPerPlatformRL5InstructionSet();
	Settings->InstructionSet.PerPlatform.Add(PlatformName, static_cast<int32>(ERL5InstructionSet::AVX));
	const auto CookFor = [&Whole, Game, PlatformName](EDNA3CookedContent Level, TArray<uint8>& OutCooked)
	{
		UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		bool bCooked = Source->Import(Whole.Image.ToSharedRef(), Whole.Composition);
		Source->CookedContent.PerPlatform.Add(PlatformName, static_cast<int32>(Level));
		bCooked = bCooked && CookSave(*Source, OutCooked, Game);
		Source->MarkAsGarbage();
		return bCooked;
	};
	const FStreamInEditor AsAGame;
	TArray<uint8> TwinCooked;
	UDNA3Asset* TwinInAGame = nullptr;
	TSharedPtr<FRL5SharedRig> Twin;
	{
		// The residency, made here, keeps the policy.
		const FSetByCode SourceUnits(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
		if (CookFor(EDNA3CookedContent::Runtime, TwinCooked))
		{
			TwinInAGame = LoadFrom(TwinCooked, true);
			Twin = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *TwinInAGame).Rig;
		}
	}
	const FSetByCode CompiledUnits(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Compiled"));
	const rl5::Stats TwinStats = Twin.IsValid() ? Twin->GetRigLogic().GetStats() : rl5::Stats{};
	if (TestTrue(TEXT("the character cooked under Source saves, and its rig, read as a game reads it, compiles every unit from source"),
		Twin.IsValid() && TwinStats.numUnits > 0u && TwinStats.numRestoredUnits == 0u))
	{
		for (const EDNA3CookedContent Level : {EDNA3CookedContent::Compiled, EDNA3CookedContent::Runtime})
		{
			const FString What = FString::Printf(TEXT("cooked under the Compiled policy at %s"), *StaticEnum<EDNA3CookedContent>()->GetNameStringByValue(static_cast<int64>(Level)));
			TArray<uint8> Cooked;
			if (!TestTrue(*FString::Printf(TEXT("%s: the save passes"), *What), CookFor(Level, Cooked)))
			{
				continue;
			}
			UDNA3Asset* InAGame = LoadFrom(Cooked, true);
			const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *InAGame);
			const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*InAGame);
			if (TestTrue(*FString::Printf(TEXT("%s: the game's rig is made, over an image holding every rig unit exactly where the level is not Compiled units only"), *What),
				Taken.Rig.IsValid() && Residency.IsValid() && InAGame->GetImage().IsValid() && InAGame->GetImage()->HoldsEveryRigUnit() == (Level != EDNA3CookedContent::Compiled)))
			{
				const rl5::Stats Stats = Taken.Rig->GetRigLogic().GetStats();
				TestTrue(*FString::Printf(TEXT("%s: of %u units %u restored, %u refused, %u compiled from source, the twin's %u units"), *What, Stats.numUnits, Stats.numRestoredUnits,
					Stats.numRefusedUnits, Stats.numUnits - Stats.numRestoredUnits, TwinStats.numUnits),
					Stats.numUnits == TwinStats.numUnits && Stats.numRestoredUnits == Stats.numUnits && Stats.numRefusedUnits == 0u);
				TestTrue(*FString::Printf(TEXT("%s: the step record holds no fallback to source"), *What), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumSourceFallbacks == 0u);
				TestTrue(*FString::Printf(TEXT("%s: the rig, no mesh claimed, reads its names: the image holds the names' units of what it evaluates"), *What),
					FRL5SharedRigsTestSeam::GetNames(*Taken.Rig) != nullptr);
				bool bSame = Taken.Rig->GetRigLogic().GetLibraryRig().lods().length() == FComposedRig::NumLODs && Twin->GetRigLogic().GetLibraryRig().lods().length() == FComposedRig::NumLODs;
				for (uint32 LOD = 0; bSame && LOD < FComposedRig::NumLODs; ++LOD)
				{
					bSame = AreTheSameOutputsByIdAt(Taken.Rig->GetRigLogic(), Twin->GetRigLogic(), Evaluated, LOD);
				}
				TestTrue(*FString::Printf(TEXT("%s: the rig evaluates at each LOD, bit for bit by object id, as the rig of the character cooked under Source"), *What), bSame);
			}
			InAGame->MarkAsGarbage();
		}
	}
	if (TwinInAGame != nullptr)
	{
		TwinInAGame->MarkAsGarbage();
	}
	Settings->InstructionSet = InstructionSetWas;
	Settings->JointsLayout = LayoutWas;
	return true;
}

#endif
