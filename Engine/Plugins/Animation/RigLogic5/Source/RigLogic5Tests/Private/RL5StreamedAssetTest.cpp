// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AnimNode_RL5.h"
#include "DNA3Asset.h"
#include "DNA3AssetCustomVersion.h"
#include "DNA3AssetTestSeam.h"
#include "DNA3AssetUserData.h"
#include "DNA3BulkByteSource.h"
#include "DNA3Image.h"
#include "DNA3ImageBulkData.h"
#include "DNA3ImageExtension.h"
#include "DNA3ImportReport.h"
#include "DNA3Module.h"
#include "DNA3VendoredRevisions.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5ImageExtension.h"
#include "RL5MeshNames.h"
#include "RL5RigLogic.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Async/Async.h"
#include "Async/Future.h"
#include "Containers/ArrayView.h"
#include "Containers/SharedString.h"
#include "Cooker/CookDependencyContext.h"
#include "DerivedDataCache.h"
#include "DerivedDataCacheInterface.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataRequestOwner.h"
#include "DerivedDataValue.h"
#include "Engine/Engine.h"
#include "Hash/Blake3.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CoreDelegates.h"
#include "Misc/DataValidation.h"
#include "Misc/FeedbackContext.h"
#include "Misc/FileHelper.h"
#include "Misc/ITransactionObjectAnnotation.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "Serialization/ArchiveSavePackageData.h"
#include "Serialization/CustomVersion.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "Subsystems/EngineSubsystem.h"
#include "Subsystems/SubsystemCollection.h"
#include "UObject/ArchiveCookContext.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Linker.h"
#include "UObject/LinkerLoad.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <dna3/Filters.h>
#include <dna3/Fragment.h>
#include <dna3/Types.h>
#include <n2io/Image.h>
#include <n2io/Manifest.h>
#include <riglogic5/types/Status.h>

namespace UE::RL5Module::StreamedAssetTests
{
	using namespace UE::RL5Module::Tests;

	static bool HasLogged(const FBindLog& Log, const TCHAR* What)
	{
		for (const FString& Line : Log.Lines)
		{
			if (Line.Contains(What))
			{
				return true;
			}
		}
		return false;
	}

	// The offset of an 8-byte word of a unit no stored layout keeps in its inline data that, overwritten with ones, leaves
	// bytes the load gates take and the unit layout gate refuses; INDEX_NONE where no word does.
	static int32 FindBreakingWordPastTheInlineData(TConstArrayView<uint8> Bytes)
	{
		for (const FUnitExtent& Extent : ExtentsOf(Bytes))
		{
			if (FDNA3ImageTestSeam::IsInlineUnit(Extent.Entry.type))
			{
				continue;
			}
			for (uint64 Offset = Extent.Offset; Offset + 8 <= Extent.Offset + static_cast<uint64>(Extent.Entry.size); Offset += 8)
			{
				TArray<uint8> Broken(Bytes);
				FMemory::Memset(Broken.GetData() + Offset, 0xFF, 8);
				const TSharedPtr<FDNA3Image> Loaded = FDNA3ImageTestSeam::Load(MoveTemp(Broken)).Image;
				if (Loaded.IsValid() && Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout).status == dna3::Status::CorruptUnit)
				{
					return static_cast<int32>(Offset);
				}
			}
		}
		return INDEX_NONE;
	}

	static TArray<uint8> BytesOf(const FByteBulkData& Payload)
	{
		TArray<uint8> Bytes;
		if (Payload.GetBulkDataSize() > 0)
		{
			Bytes.Append(static_cast<const uint8*>(Payload.LockReadOnly()), static_cast<int32>(Payload.GetBulkDataSize()));
			Payload.Unlock();
		}
		return Bytes;
	}

	// A stored layout as an archive gives it: the fields FDNA3ImageBulkData::Serialize reads, and the counts
	// the archive names where they are not the arrays' own.
	struct FLayout
	{
		explicit FLayout(const FDNA3ImageBulkData& BulkData)
			: InlineData(BulkData.GetInlineData())
			, Ranges(BulkData.GetRanges())
		{
			for (int32 Payload = 0; Payload < BulkData.GetNumPayloads(); ++Payload)
			{
				Payloads.Add(BytesOf(BulkData.GetPayload(Payload)));
			}
			NumInlineData = InlineData.Num();
			NumPayloads = Payloads.Num();
			NumRanges = Ranges.Num();
			ImageSize = BulkData.GetImageSize();
		}

		// The manifest the inline data starts with names, for its unit of Type, Size bytes of the image from
		// Offset on; false where it names no unit of Type.
		bool Place(n2io::UnitType Type, uint64 Offset, uint64 Size)
		{
			for (n2io::Index& Entry : *n2io::indexTableOf(reinterpret_cast<char*>(InlineData.GetData())))
			{
				if (Entry.type == Type)
				{
					const uint64 Field = static_cast<uint64>(reinterpret_cast<const uint8*>(&Entry.ptr) - InlineData.GetData());
					Entry.ptr.relOffset = static_cast<n2io::RelOffType>(Offset) - static_cast<n2io::RelOffType>(Field);
					Entry.size = Size;
					return true;
				}
			}
			return false;
		}

		TArray<uint8> InlineData;
		TArray<TArray<uint8>> Payloads;
		TArray<FDNA3StoredRange> Ranges;
		int32 NumInlineData = 0;
		int32 NumPayloads = 0;
		int32 NumRanges = 0;
		int64 ImageSize = 0;
		// Whether the archive that gives the layout says how many bytes it holds.
		bool bArchiveSaysItsSize = true;
		// Where an archive that says what it holds says it ends, the bytes behind that end there to be read
		// as the bytes behind its export are under the cooked loader, which holds no read to its export;
		// INDEX_NONE: at its last byte.
		int64 SaidEnd = INDEX_NONE;
		// The linker the archive says it reads for; none by default.
		FLinker* Linker = nullptr;
	};

	// The bytes of a range as a save writes it.
	static constexpr int64 StoredRangeSize = static_cast<int64>(2 * sizeof(uint64) + sizeof(int32));

	// An archive that says of its size what it is asked to, INDEX_NONE for one that does not say, and counts
	// the bytes it is asked for until it is in error, from when on it reads none.
	class FLayoutArchive final : public FObjectAndNameAsStringProxyArchive
	{
	public:
		FLayoutArchive(FArchive& InInner, int64 InSaid)
			: FObjectAndNameAsStringProxyArchive(InInner, false)
			, Said(InSaid)
		{
		}

		virtual int64 TotalSize() override
		{
			return Said;
		}

		virtual FLinker* GetLinker() override
		{
			return Linker != nullptr ? Linker : FObjectAndNameAsStringProxyArchive::GetLinker();
		}

		virtual void Serialize(void* Data, int64 Num) override
		{
			NumAsked += IsError() ? 0 : Num;
			FObjectAndNameAsStringProxyArchive::Serialize(Data, Num);
		}

		int64 Said;
		int64 NumAsked = 0;
		FLinker* Linker = nullptr;
	};

	// Layout as a save writes it.
	static TArray<uint8> SaveLayout(const FLayout& Layout, UObject* Owner)
	{
		TArray<uint8> Saved;
		FMemoryWriter Writer(Saved, true);
		FObjectAndNameAsStringProxyArchive Saving(Writer, false);
		int32 NumInlineData = Layout.NumInlineData;
		Saving << NumInlineData;
		Saving.Serialize(const_cast<uint8*>(Layout.InlineData.GetData()), Layout.InlineData.Num());
		int32 NumPayloads = Layout.NumPayloads;
		Saving << NumPayloads;
		for (const TArray<uint8>& Held : Layout.Payloads)
		{
			FByteBulkData Payload;
			Payload.Lock(LOCK_READ_WRITE);
			FMemory::Memcpy(Payload.Realloc(Held.Num()), Held.GetData(), Held.Num());
			Payload.Unlock();
			Payload.Serialize(Saving, Owner);
		}
		int32 NumRanges = Layout.NumRanges;
		Saving << NumRanges;
		for (FDNA3StoredRange Range : Layout.Ranges)
		{
			Saving << Range.ImageOffset;
			Saving << Range.PayloadOffset;
			Saving << Range.Payload;
		}
		int64 NumImageBytes = Layout.ImageSize;
		Saving << NumImageBytes;
		return Saved;
	}

	// What the image's bulk data makes of Layout read from an archive at the asset's layout Version; bOutError,
	// whether the load left the archive in error; OutNumAskedBehind (optional), the bytes the load asked
	// of the archive behind the end it says, behind its last byte where it does not say.
	static TSharedRef<FDNA3ImageBulkData> LoadLayout(const FLayout& Layout, UObject* Owner, int32 Version, bool& bOutError, int64* OutNumAskedBehind = nullptr)
	{
		TArray<uint8> Saved = SaveLayout(Layout, Owner);
		FMemoryReader Reader(Saved, true);
		FCustomVersionContainer Versions = FCurrentCustomVersions::GetAll();
		Versions.SetVersion(FDNA3AssetCustomVersion::GUID, Version, TEXT("DNA3AssetVersion"));
		Reader.SetCustomVersions(Versions);
		const int64 End = Layout.SaidEnd != INDEX_NONE ? Layout.SaidEnd : static_cast<int64>(Saved.Num());
		FLayoutArchive Loading(Reader, Layout.bArchiveSaysItsSize ? End : static_cast<int64>(INDEX_NONE));
		Loading.Linker = Layout.Linker;
		const TSharedRef<FDNA3ImageBulkData> BulkData = MakeShared<FDNA3ImageBulkData>();
		BulkData->Serialize(Loading, Owner, Version);
		bOutError = Loading.IsError();
		if (OutNumAskedBehind != nullptr)
		{
			*OutNumAskedBehind = FMath::Max<int64>(0, Loading.NumAsked - End);
		}
		return BulkData;
	}

	// No byte, and no allocation of the inline data or the ranges: the view of an array that keeps none starts
	// at no address.
	static bool HoldsNothing(const FDNA3ImageBulkData& BulkData)
	{
		return BulkData.GetImageSize() == 0 && BulkData.GetRanges().Num() == 0 && BulkData.GetFirstInlineRange().Num() == 0
			&& BulkData.GetNumPayloads() == 0
			&& BulkData.GetInlineData().GetData() == nullptr && BulkData.GetRanges().GetData() == nullptr;
	}

	static bool SameRanges(TConstArrayView<FDNA3StoredRange> A, TConstArrayView<FDNA3StoredRange> B)
	{
		bool bSame = A.Num() == B.Num();
		for (int32 Index = 0; bSame && Index < A.Num(); ++Index)
		{
			bSame = A[Index].ImageOffset == B[Index].ImageOffset && A[Index].PayloadOffset == B[Index].PayloadOffset && A[Index].Payload == B[Index].Payload;
		}
		return bSame;
	}

	// From with range Boundary started at image byte At, which lies strictly between the starts of the ranges around it,
	// and its inline data, payloads and payload offsets cut again from the image's Bytes as Create cuts them: each range's
	// bytes behind those its payload's ranges ahead of it took.
	static FLayout MoveBoundary(const FLayout& From, TConstArrayView<uint8> Bytes, int32 Boundary, uint64 At)
	{
		FLayout Layout = From;
		Layout.Ranges[Boundary].ImageOffset = At;
		Layout.InlineData.Reset();
		for (TArray<uint8>& Payload : Layout.Payloads)
		{
			Payload.Reset();
		}
		for (int32 Index = 0; Index < Layout.Ranges.Num(); ++Index)
		{
			FDNA3StoredRange& Range = Layout.Ranges[Index];
			if (Range.Payload == FDNA3StoredRange::NoBytes)
			{
				continue;
			}
			const uint64 End = Index + 1 < Layout.Ranges.Num() ? Layout.Ranges[Index + 1].ImageOffset : static_cast<uint64>(Layout.ImageSize);
			TArray<uint8>& Held = Range.Payload == INDEX_NONE ? Layout.InlineData : Layout.Payloads[Range.Payload];
			Range.PayloadOffset = static_cast<uint64>(Held.Num());
			Held.Append(Bytes.GetData() + Range.ImageOffset, static_cast<int32>(End - Range.ImageOffset));
		}
		Layout.NumInlineData = Layout.InlineData.Num();
		return Layout;
	}

	// The offset at which Holder holds Held where it holds it once; INDEX_NONE where it holds it never or
	// more than once.
	static int32 FindOnce(TConstArrayView<uint8> Holder, TConstArrayView<uint8> Held)
	{
		int32 Found = INDEX_NONE;
		for (int32 Offset = 0; Offset + Held.Num() <= Holder.Num(); ++Offset)
		{
			if (FMemory::Memcmp(Holder.GetData() + Offset, Held.GetData(), Held.Num()) == 0)
			{
				if (Found != INDEX_NONE)
				{
					return INDEX_NONE;
				}
				Found = Offset;
			}
		}
		return Found;
	}
}

// The stored layout of an image for streaming: its ranges start at the image's first byte and ascend, the inline data and the
// payloads hold as many bytes as the image and put together are the image, byte for byte. The inline data holds
// the manifest and the fragment's Required units; every other unit lies whole in one range
// of the payload of the LOD it is stored at. An image streamed from the stored layout holds, behind a fetch
// through the filter of LODs N to the last, exactly the inline units and those stored at LODs N on; behind a
// fetch of the rest it is whole and valid. An asset takes no streamed
// image: it holds no bytes to store. An image of two DNA3 assets is stored by unit as one of one asset is: a
// payload per LOD of the longer axis, the inline data holding the Required units of both fragments.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAStoredLayoutCoversEveryByteOnce,
	"RigLogic5.DNA3.Asset.AStoredLayoutCoversEveryByteOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAStoredLayoutCoversEveryByteOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	constexpr int32 NumLODs = 3;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, NumLODs);
	if (Bytes.IsEmpty())
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Whole = FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes)).Image;
	const TSharedPtr<FDNA3ImageBulkData> StoredLayout = Whole.IsValid() ? FDNA3ImageBulkData::Create(*Whole) : nullptr;
	if (!TestTrue(TEXT("the stored layout of the image is created"), StoredLayout.IsValid()))
	{
		return false;
	}
	TestTrue(TEXT("the stored layout names the image's length, its first inline range to the last Required unit's end and one payload a LOD"),
		StoredLayout->GetImageSize() == Bytes.Num() && StoredLayout->GetFirstInlineRange().Num() == FirstInlineRangeLength(Bytes) && StoredLayout->GetNumPayloads() == NumLODs);
	const FDNA3ReadCount OfTheWhole = FDNA3ImageTestSeam::GetReadCount(*Whole);
	TestTrue(TEXT("a whole image's read count is zero"), OfTheWhole.NumBytesRead == 0u && OfTheWhole.NumBytesCopied == 0u);

	const TConstArrayView<FDNA3StoredRange> Ranges = StoredLayout->GetRanges();
	bool bAscending = Ranges.Num() > 0 && Ranges[0].ImageOffset == 0 && Ranges[0].Payload == INDEX_NONE;
	for (int32 Index = 1; bAscending && Index < Ranges.Num(); ++Index)
	{
		bAscending = Ranges[Index].ImageOffset > Ranges[Index - 1].ImageOffset && Ranges[Index].ImageOffset < static_cast<uint64>(Bytes.Num());
	}
	TestTrue(TEXT("the ranges start at the image's first byte, in the inline data, and ascend"), bAscending);
	int64 NumHeld = StoredLayout->GetInlineData().Num();
	for (int32 Payload = 0; Payload < StoredLayout->GetNumPayloads(); ++Payload)
	{
		NumHeld += StoredLayout->GetPayload(Payload).GetBulkDataSize();
	}
	TestTrue(TEXT("the inline data and the payloads hold as many bytes as the image"), NumHeld == Bytes.Num());
	TOptional<TArray<uint8>> PutTogether;
	TestTrue(TEXT("put together they are the image, byte for byte"), (PutTogether = FDNA3AssetTestSeam::ReadWhole(StoredLayout.ToSharedRef())).IsSet() && HoldSameBytes(*PutTogether, Bytes));
	TestTrue(TEXT("the inline data starts with the image's first bytes: the manifest and the Required units"),
		FirstInlineRangeLength(Bytes) > ManifestLength(Bytes) && HoldSameBytes(StoredLayout->GetFirstInlineRange(), TConstArrayView<uint8>(Bytes).Left(FirstInlineRangeLength(Bytes))));

	// Where each unit lies against where its type and the LOD it is stored at say, that LOD found here by the one-LOD filters.
	const TArray<FUnitExtent> Extents = ExtentsOf(Bytes);
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = Whole->TryLock();
	bool bInItsPayload = Extents.Num() > 0;
	int32 NumInTheInlineData = 0;
	int32 JointPayloads[NumLODs] = {INDEX_NONE, INDEX_NONE, INDEX_NONE};
	for (const FUnitExtent& Extent : Extents)
	{
		const TOptional<FDNA3FoundRange> Found = StoredLayout->FindRange(Extent.Offset);
		const FDNA3StoredRange* Range = Found.IsSet() ? Found->Range : nullptr;
		const uint64 Held = Found.IsSet() ? Found->Size : 0;
		const bool bInlineData = FDNA3ImageTestSeam::IsInlineUnit(Extent.Entry.type);
		NumInTheInlineData += bInlineData ? 1 : 0;
		const int32 Expected = bInlineData ? INDEX_NONE : LODOf(Extent.Entry, LockedWhole->GetDNA(), NumLODs);
		bInItsPayload &= Range != nullptr && Range->Payload == Expected && Held >= static_cast<uint64>(Extent.Entry.size);
		if (Range != nullptr && Extent.Entry.type == dna3::units::jointIdTable && Extent.Entry.id < static_cast<n2io::UnitId>(NumLODs))
		{
			JointPayloads[Extent.Entry.id] = Range->Payload;
		}
	}
	TestTrue(TEXT("every unit lies whole in one range: of the inline data for a Required unit, of the payload of the LOD it is stored at for any other"), bInItsPayload && NumInTheInlineData == 2);
	TestTrue(TEXT("the joint stored at LOD N lies in the payload of LOD N"), JointPayloads[0] == 0 && JointPayloads[1] == 1 && JointPayloads[2] == 2);

	for (int32 FirstLOD = NumLODs - 1; FirstLOD >= 0; --FirstLOD)
	{
		const TSharedPtr<FDNA3Image> Streamed = FDNA3ImageTestSeam::Load(StoredLayout->GetFirstInlineRange(), MakeUnique<FDNA3BulkByteSource>(StoredLayout.ToSharedRef())).Image;
		if (!TestTrue(TEXT("the stored layout's manifest loads"), Streamed.IsValid()))
		{
			return false;
		}
		const dna3::filters::LODFilter Window(static_cast<uint32>(FirstLOD), static_cast<uint32>(NumLODs - 1), nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> LockedStreamed = Streamed->TryLockToFetch();
		const UE::Tasks::FTaskEvent Request(UE_SOURCE_LOCATION);
		const bool bTheInlineUnits = FetchTheInlineUnits(LockedStreamed);
		LockedStreamed.ExpectFetch(Request).Fetch(&Window, Request);
		const bool bLanded = bTheInlineUnits && Request.IsCompleted() && LockedStreamed.Commit() == n2io::ReadResult::Status::Done;
		const TArray<FUnitState> Units = UnitsOf(LockedStreamed);
		bool bTheWindowsPayloads = bLanded && Units.Num() == Extents.Num();
		for (int32 Index = 0; bTheWindowsPayloads && Index < Units.Num(); ++Index)
		{
			const n2io::Index& Entry = Extents[Index].Entry;
			const bool bInlineData = FDNA3ImageTestSeam::IsInlineUnit(Entry.type);
			const bool bWanted = bInlineData || LODOf(Entry, LockedWhole->GetDNA(), NumLODs) >= FirstLOD;
			bTheWindowsPayloads = Units[Index].Status == (bWanted ? n2io::UnitStatus::Ready : n2io::UnitStatus::Unfetched);
		}
		TestTrue(*FString::Printf(TEXT("LODs %d to the last: the fetch brings exactly the inline units and those stored at LODs %d on"), FirstLOD, FirstLOD), bTheWindowsPayloads);
		const FDNA3ReadCount AtTheWindow = FDNA3ImageTestSeam::GetReadCount(*Streamed);
		const uint64 ResidentAtTheWindow = ResidentSizeOf(LockedStreamed);
		const UE::Tasks::FTaskEvent Rest(UE_SOURCE_LOCATION);
		LockedStreamed.ExpectFetch(Rest).Fetch(nullptr, Rest);
		TestTrue(*FString::Printf(TEXT("LODs %d to the last: behind a fetch of the rest the image is whole and valid"), FirstLOD),
			Rest.IsCompleted() && LockedStreamed.Commit() == n2io::ReadResult::Status::Done && NumWithStatus(UnitsOf(LockedStreamed), n2io::UnitStatus::Ready) == Units.Num() && static_cast<bool>(LockedStreamed->GetDNA().validate(dna3::ValidationTier::All)));
		const FDNA3ReadCount AtTheRest = FDNA3ImageTestSeam::GetReadCount(*Streamed);
		TestTrue(*FString::Printf(TEXT("LODs %d to the last: each fetch's answered bytes, copied from the payloads in memory and none read, are the resident bytes it added to those the load's first inline range held"), FirstLOD),
			AtTheWindow.NumBytesCopied + FirstInlineRangeUnitBytes(Bytes) == ResidentAtTheWindow && AtTheRest.NumBytesCopied - AtTheWindow.NumBytesCopied == ResidentSizeOf(LockedStreamed) - ResidentAtTheWindow
			&& ResidentAtTheWindow > 0u && AtTheRest.NumBytesRead == 0u);
	}
	TestFalse(TEXT("a streamed image has no stored layout: it holds no bytes"), FDNA3ImageBulkData::Create(*FDNA3ImageTestSeam::Load(StoredLayout->GetFirstInlineRange(), MakeUnique<FDNA3BulkByteSource>(StoredLayout.ToSharedRef())).Image).IsValid());
	{
		const TSharedPtr<FDNA3Image> Streamed = FDNA3ImageTestSeam::Load(StoredLayout->GetFirstInlineRange(), MakeUnique<FDNA3BulkByteSource>(StoredLayout.ToSharedRef())).Image;
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		bool bFetched = false;
		if (Streamed.IsValid())
		{
			// Its fetch lock ends at once: the next one answers the landed reads.
			const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
			Streamed->TryLockToFetch().ExpectFetch(Fetched).Fetch(nullptr, Fetched);
			bFetched = Fetched.IsCompleted() && NumWithStatus(UnitsOf(Streamed->TryLockToFetch()), n2io::UnitStatus::Ready) == Extents.Num();
		}
		TestTrue(TEXT("an asset refuses a streamed image, every unit of it fetched, and stores nothing of it"),
			bFetched && !Asset->Import(Streamed.ToSharedRef()) && !Asset->GetImage().IsValid() && FDNA3AssetTestSeam::GetBulkData(*Asset)->GetImageSize() == 0 && RegistryTag(*Asset, TEXT("NumFragments")).IsEmpty());
		Asset->MarkAsGarbage();
	}

	{
		const FComposedRig Composed = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
		const TSharedPtr<FDNA3ImageBulkData> ComposedStoredLayout = Composed.Image.IsValid() ? FDNA3ImageBulkData::Create(*Composed.Image) : nullptr;
		if (!TestTrue(TEXT("an image of two DNA3 assets has a stored layout"), ComposedStoredLayout.IsValid()))
		{
			return false;
		}
		const TConstArrayView<uint8> ComposedBytes = Composed.Image->GetBytes();
		TOptional<TArray<uint8>> ComposedPutTogether;
		TestTrue(TEXT("its stored layout holds a payload per LOD of the longer axis and, put together, is the image, byte for byte"),
			ComposedStoredLayout->GetNumPayloads() == static_cast<int32>(FComposedRig::NumMemberLODs) && (ComposedPutTogether = FDNA3AssetTestSeam::ReadWhole(ComposedStoredLayout.ToSharedRef())).IsSet() && HoldSameBytes(*ComposedPutTogether, ComposedBytes));
		bool bEachInItsPayload = true;
		int32 NumComposedInTheInlineData = 0;
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedComposed = Composed.Image->TryLock();
		for (const FUnitExtent& Extent : ExtentsOf(ComposedBytes))
		{
			const TOptional<FDNA3FoundRange> Found = ComposedStoredLayout->FindRange(Extent.Offset);
			const FDNA3StoredRange* Range = Found.IsSet() ? Found->Range : nullptr;
			const uint64 Held = Found.IsSet() ? Found->Size : 0;
			const bool bInlineData = FDNA3ImageTestSeam::IsInlineUnit(Extent.Entry.type);
			NumComposedInTheInlineData += bInlineData ? 1 : 0;
			const int32 Expected = bInlineData ? INDEX_NONE : LODOf(Extent.Entry, LockedComposed->GetDNA(), static_cast<int32>(FComposedRig::NumMemberLODs));
			bEachInItsPayload &= Range != nullptr && Range->Payload == Expected && Held >= static_cast<uint64>(Extent.Entry.size);
		}
		TestTrue(TEXT("every unit of either asset lies whole in one range: of the inline data for a Required unit, of the payload of the LOD it is stored at for any other"),
			bEachInItsPayload && NumComposedInTheInlineData == 5);
	}
	return true;
}

// An asset as a cook saves it and a load gives it back. The cook's save, under the source representation, creates the stored layout of the image; the asset goes on
// handing out its whole one. Loaded in an editor the stored asset hands out the whole image, byte for byte the
// one that was cooked, keeps no stored pieces, and compiles its rig; an editor's save stores the stored layout as a
// cook's does. Loaded as a game loads it - under the editor's console variable - it keeps the stored layout and hands out a streamed image holding the inline data's
// units and no other, and its shared rig, behind the one fetch of every unit, is the editor's: the same
// LODs, the same neutral values.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetACookedAssetLoadsBack,
	"RigLogic5.DNA3.Asset.ACookedAssetLoadsBackWholeInAnEditorAndStreamedAsInAGame",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetACookedAssetLoadsBack::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	constexpr uint32 NumLODs = 3u;
	const FAuthoredRig Rig = AuthorRig(*this, NumLODs);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	UDNA3Asset* Source = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TArray<uint8> Cooked;
	bool bCooked = false;
	{
		// The source units alone: the cook stores the image as it was authored, byte for byte.
		const FSetByCode SourceUnits(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
		bCooked = Source->Import(Rig.Image.ToSharedRef()) && CookSave(*Source, Cooked);
	}
	if (!TestTrue(TEXT("an asset takes the image and a cook saves it"), bCooked))
	{
		return false;
	}
	const TSharedPtr<const FDNA3Image> SourceImage = Source->GetImage();
	TestTrue(TEXT("the cook's save leaves the asset handing out its whole image"), SourceImage.IsValid() && !SourceImage->IsStreamed() && HoldSameBytes(SourceImage->GetBytes(), Bytes));

	UDNA3Asset* InAnEditor = LoadFrom(Cooked, true);
	const TSharedRef<const FDNA3ImageBulkData> BulkData = FDNA3AssetTestSeam::GetBulkData(*InAnEditor);
	TestTrue(TEXT("in an editor the cooked asset keeps no stored pieces"), BulkData->GetImageSize() == 0 && BulkData->GetNumPayloads() == 0);
	const TSharedPtr<const FDNA3Image> WholeAgain = InAnEditor->GetImage();
	if (!TestTrue(TEXT("in an editor it hands out the whole image"), WholeAgain.IsValid() && !WholeAgain->IsStreamed()))
	{
		return false;
	}
	TestTrue(TEXT("byte for byte the image that was cooked"), HoldSameBytes(WholeAgain->GetBytes(), Bytes));
	FRL5RigResult EditorTaken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *InAnEditor);
	const TSharedPtr<FRL5SharedRig> EditorRig = MoveTemp(EditorTaken.Rig);
	if (!TestTrue(TEXT("and compiles its rig"), EditorRig.IsValid() && static_cast<bool>(EditorTaken.Result)))
	{
		return false;
	}
	{
		TArray<uint8> EditorSaved = SerializedState(*InAnEditor);
		const FStreamInEditor KeepsTheBulkData;
		UDNA3Asset* Resaved = LoadFrom(EditorSaved, false);
		const TSharedRef<const FDNA3ImageBulkData> ResavedBulkData = FDNA3AssetTestSeam::GetBulkData(*Resaved);
		TOptional<TArray<uint8>> PutTogether;
		TestTrue(TEXT("an editor's save stores the image's stored layout: one payload a LOD, the image's length, byte for byte the image joined"),
			ResavedBulkData->GetImageSize() == Bytes.Num() && ResavedBulkData->GetNumPayloads() == static_cast<int32>(NumLODs)
			&& (PutTogether = FDNA3AssetTestSeam::ReadWhole(ResavedBulkData)).IsSet() && HoldSameBytes(*PutTogether, Bytes));
		Resaved->MarkAsGarbage();
	}

	{
		const FStreamInEditor AsAGame;
		if (!TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
		{
			return false;
		}
		UDNA3Asset* InAGame = LoadFrom(Cooked, true);
		const TSharedPtr<const FDNA3Image> Streamed = InAGame->GetImage();
		if (!TestTrue(TEXT("as a game loads it, the asset hands out a streamed image"), Streamed.IsValid() && Streamed->IsStreamed()))
		{
			return false;
		}
		const TSharedRef<const FDNA3ImageBulkData> GameBulkData = FDNA3AssetTestSeam::GetBulkData(*InAGame);
		TestTrue(TEXT("the cooked asset stores the image's stored layout: inline data, one payload a LOD, the image's length"),
			GameBulkData->GetImageSize() == Bytes.Num() && GameBulkData->GetNumPayloads() == static_cast<int32>(NumLODs));
		const TArray<FUnitState> Units = UnitsOf(Streamed->TryLock());
		TestTrue(TEXT("holding the inline units and no other"), Units.Num() > 2 && HoldsTheInlineUnitsAlone(Streamed->TryLock()));
		const FDNA3ReadCount AtTheLoad = FDNA3ImageTestSeam::GetReadCount(*Streamed);
		TestTrue(TEXT("the load's first inline range held the Required units and its fetch answered the bytes of the inline units beside them"),
			FirstInlineRangeUnitBytes(Bytes) > 0u && AtTheLoad.NumBytesRead + AtTheLoad.NumBytesCopied + FirstInlineRangeUnitBytes(Bytes) == ResidentSizeOf(Streamed->TryLock()));
		TestTrue(TEXT("its descriptor answers at once"), Streamed->TryLock()->GetDNA().fragments()[0]->descriptor().numLODs() == NumLODs);

		FRL5RigResult GameTaken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *InAGame);
		const TSharedPtr<FRL5SharedRig> GameRig = MoveTemp(GameTaken.Rig);
		if (!TestTrue(TEXT("its shared rig compiles behind the one fetch of every unit, whose reads the call waits for"),
			GameRig.IsValid() && static_cast<bool>(GameTaken.Result) && GameTaken.Fetch == ERL5ImageFetch::Resident))
		{
			return false;
		}
		bool bUnloadedBehindTheRig = false;
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedStreamed = Streamed->TryLock();
			bUnloadedBehindTheRig = HoldsTheInlineUnitsAlone(LockedStreamed) && NumWithStatus(UnitsOf(LockedStreamed), n2io::UnitStatus::Ready) < Units.Num();
		}
		TestTrue(TEXT("the units are unloaded behind the rig in that call: the image holds its inline data alone"), bUnloadedBehindTheRig);
		const TConstArrayView<float> EditorNeutral = EditorRig->GetRigLogic().GetValues(rl5::AddressSpace::Transform);
		const TConstArrayView<float> GameNeutral = GameRig->GetRigLogic().GetValues(rl5::AddressSpace::Transform);
		TestTrue(TEXT("and the rig is the editor's: the same LODs and neutral values"),
			GameRig->GetRigLogic().GetLibraryRig().lods().length() == EditorRig->GetRigLogic().GetLibraryRig().lods().length() && EditorNeutral.Num() > 0 && EditorNeutral.Num() == GameNeutral.Num()
			&& FMemory::Memcmp(EditorNeutral.GetData(), GameNeutral.GetData(), EditorNeutral.Num() * sizeof(float)) == 0);
		InAGame->MarkAsGarbage();
	}
	InAnEditor->MarkAsGarbage();
	Source->MarkAsGarbage();
	return true;
}

// An image one file version above the library's is refused with its own sentence, which names that
// version and sends the user to a newer build and not to an import, logged once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetNewerFileVersion,
	"RigLogic5.DNA3.Asset.ANewerImageIsRefusedWithItsOwnSentence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetNewerFileVersion::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());

	{
		// The header's version word, behind its signature, raised by one major revision.
		const auto RaiseTheFileVersion = [](TArrayView<uint8> Stored)
		{
			uint32 Version = 0;
			FMemory::Memcpy(&Version, Stored.GetData() + offsetof(n2io::ImageHeader, version), sizeof(Version));
			++Version;
			FMemory::Memcpy(Stored.GetData() + offsetof(n2io::ImageHeader, version), &Version, sizeof(Version));
		};
		FStoredAsset Newer;
		// The one line, which names the stored file version and sends to a newer build and not to an import, is the load's.
		const uint32 Latest = static_cast<uint32>(dna3::FileVersion::latest);
		const FString Sentence = FString::Printf(TEXT("the stored image is at file version %u.%u, above the %u.%u this build reads; open the asset with a build that reads it"),
			(Latest + 1) >> 16, (Latest + 1) & 0xFFFFu, Latest >> 16, Latest & 0xFFFFu);
		AddExpectedErrorPlain(TEXT("NewerFileVersion: ") + Sentence, EAutomationExpectedErrorFlags::Contains, 1);
		if (!Newer.Store(*this, TEXT("NewerFileVersion"), Bytes, [](UDNA3Asset&) {}, RaiseTheFileVersion))
		{
			return false;
		}
		TestFalse(TEXT("an image one file version above the library's: no image"), Newer.Asset->GetImage().IsValid());
		TestFalse(TEXT("asked again, no image and no second line"), Newer.Asset->GetImage().IsValid());
		FDataValidationContext Context;
		TestTrue(TEXT("data validation fails on it"), Newer.Asset->IsDataValid(Context) == EDataValidationResult::Invalid);
	}
	return true;
}

// A node on a mesh whose asset is stored in a package as its stored layout and streamed, as in a game, no payload of the
// package in memory: the frame's end behind the LOD the node's first update reported issues the fetch of the image the asset hands
// out and launches the task behind it; once its reads have landed and a frame's end has taken what the task made,
// the next bind binds the node, which evaluates bit for bit as on the whole image, the payloads still not in memory.
// Which of the package's read and the game thread comes first, and so what the node does until then, is not the
// test's to say.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeBindsBehindTheFetchOfItsPackagesImage,
	"RigLogic5.RL5.AnimNode.BindsBehindTheFetchOfAStoredPackagesStreamedImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeBindsBehindTheFetchOfItsPackagesImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	FAnimNodeFixture Fixture;
	if (!TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable) || !Fixture.BuildMesh(*this, false))
	{
		return false;
	}
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("NodeStreamed"), Fixture.Rig.Image->GetBytes()))
	{
		return false;
	}
	const TSharedRef<const FDNA3ImageBulkData> BulkData = FDNA3AssetTestSeam::GetBulkData(*Stored.Asset);
	const auto IsAPayloadInMemory = [&BulkData]()
	{
		bool bInMemory = false;
		for (int32 Payload = 0; Payload < BulkData->GetNumPayloads(); ++Payload)
		{
			bInMemory |= BulkData->GetPayload(Payload).GetBulkDataSize() > 0 && BulkData->GetPayload(Payload).IsBulkDataLoaded();
		}
		return bInMemory;
	};
	if (!TestTrue(TEXT("the loaded asset stores the image's stored layout, no payload in memory"), BulkData->GetImageSize() > 0 && !IsAPayloadInMemory()))
	{
		return false;
	}
	Fixture.AttachAsset(*this, Stored.Asset);

	FBindLog Binds;
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<const FDNA3Image> Streamed = Stored.Asset->GetImage();
	if (!TestTrue(TEXT("the asset hands out a streamed image"), Streamed.IsValid() && Streamed->IsStreamed()))
	{
		return false;
	}
	// The node's first update reports its LOD; the frame's end behind it issues the fetch and launches the task behind it.
	Fixture.Tick();
	EndFrames(*Stored.Asset, FApp::GetCurrentTime());
	if (!TestTrue(TEXT("the fetch's reads land"), WaitUntil([&Streamed]() { return !Streamed->HasFetchInFlight(); })))
	{
		return false;
	}
	EndFrames(*Stored.Asset, FApp::GetCurrentTime());
	Fixture.Tick();
	TestNotNull(TEXT("behind the fetch the next bind binds the node"), Fixture.Native()->GetRigInstance());
	TestTrue(TEXT("and says so"), HasLogged(Binds, TEXT("RigLogic 5 node bound")));
	const float Zero[FAuthoredRig::NumControls] = {0.0f, 0.0f};
	FAnimNodeFixture::FExpected Expected;
	if (!Fixture.Expect(*this, Zero, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("the streamed image, zero controls"), Expected);
	TestFalse(TEXT("no payload of the package is in memory behind the fetch"), IsAPayloadInMemory());
	return true;
}

// The stored layout is validated by its load. A stored layout read back from an archive is the stored layout: the image's length,
// its first inline range, its bytes, from an archive that says what it holds and from one that does not. A layout
// that is not as FDNA3ImageBulkData states it - inline data longer than its archive, a count past its ceiling,
// more ranges named than the archive holds, an archive that says it ends ahead of the layout's last byte
// and would read on behind that end, ranges that do not start at the image's first byte or do not
// ascend to its last, a range of a payload the layout does not hold, one that does not start where the
// range ahead of it in its payload ends, one past its payload's end - is refused with its sentence, the archive in
// error, and leaves a stored image that holds nothing, no allocation of the inline data or the ranges kept, the archive
// asked for no byte behind the end it says and, where it does not say, for one block of the inline data at most behind
// its last. So is a layout above the one this build reads (the custom versions its packages were saved at ahead of
// the layout's first value among them), with a sentence that sends to an import; the asset of such a load hands out no
// image and says the same. What the manifest says is the streaming load's: inline data
// shorter than the manifest, a Required unit the manifest places outside the inline data or ahead of the image, such
// units that together name more bytes than the inline data holds, are refused by a game's load with CorruptManifest; a
// Required unit a later inline range holds, by GateUnitExtents behind it; the stored layout, its last inline unit a
// Required one, loads.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAStoredLayoutThatIsNotAsStatedIsRefused,
	"RigLogic5.DNA3.Asset.AStoredLayoutThatIsNotAsStatedIsRefusedWithItsSentence",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAStoredLayoutThatIsNotAsStatedIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	if (Bytes.IsEmpty())
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Whole = FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes)).Image;
	const TSharedPtr<FDNA3ImageBulkData> StoredLayout = Whole.IsValid() ? FDNA3ImageBulkData::Create(*Whole) : nullptr;
	if (!TestTrue(TEXT("the stored layout of the image has more than two ranges"), StoredLayout.IsValid() && StoredLayout->GetRanges().Num() > 2))
	{
		return false;
	}
	UDNA3Asset* Owner = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const int32 Latest = FDNA3AssetCustomVersion::LatestVersion;
	const FLayout AsStoredLayout(*StoredLayout);
	{
		bool bError = true;
		const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(AsStoredLayout, Owner, Latest, bError);
		TOptional<TArray<uint8>> PutTogether;
		TestTrue(TEXT("the stored layout read back is the stored layout: no refusal, the image's length, its first inline range, its bytes"),
			!bError && BulkData->GetLoadError().IsEmpty() && BulkData->GetImageSize() == Bytes.Num()
			&& BulkData->GetFirstInlineRange().Num() == FirstInlineRangeLength(Bytes) && (PutTogether = FDNA3AssetTestSeam::ReadWhole(BulkData)).IsSet() && HoldSameBytes(*PutTogether, Bytes));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.bArchiveSaysItsSize = false;
		bool bError = true;
		const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(Layout, Owner, Latest, bError);
		TOptional<TArray<uint8>> PutTogether;
		TestTrue(TEXT("the stored layout read back from an archive that does not say what it holds is the stored layout"),
			!bError && BulkData->GetLoadError().IsEmpty() && (PutTogether = FDNA3AssetTestSeam::ReadWhole(BulkData)).IsSet() && HoldSameBytes(*PutTogether, Bytes));
	}

	const auto TestRefused = [this, Owner, Latest](const TCHAR* What, const FLayout& Layout, const TCHAR* Fault)
	{
		bool bError = false;
		int64 NumAskedBehind = 0;
		const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(Layout, Owner, Latest, bError, &NumAskedBehind);
		const FString Sentence = FString::Printf(TEXT("the stored image's layout is refused: %s; import or convert the asset again"), Fault);
		TestTrue(*FString::Printf(TEXT("%s: refused with its sentence, the archive in error"), What), bError && BulkData->GetLoadError() == Sentence);
		TestTrue(*FString::Printf(TEXT("%s: the image's bulk data holds nothing"), What), HoldsNothing(*BulkData));
		// The inline data grows by what it then asks for, a block at a time: under an archive that does not say
		// what it holds, by one block at most past what the archive gave.
		TestTrue(*FString::Printf(TEXT("%s: the archive is asked for no byte behind the end it says, for one block of the inline data at most behind its last where it does not say"), What),
			NumAskedBehind <= (Layout.bArchiveSaysItsSize ? 0 : 1 << 16));
	};
	// The payload of the image's last range, and another that holds bytes.
	const int32 LastPayload = AsStoredLayout.Ranges.Last().Payload;
	int32 InnerPayload = INDEX_NONE;
	for (int32 Payload = 0; Payload < AsStoredLayout.Payloads.Num(); ++Payload)
	{
		if (Payload != LastPayload && AsStoredLayout.Payloads[Payload].Num() >= 16)
		{
			InnerPayload = Payload;
		}
	}
	if (!TestTrue(TEXT("a payload that is not the last range's holds bytes"), InnerPayload != INDEX_NONE))
	{
		return false;
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.NumInlineData = -1;
		TestRefused(TEXT("a negative inline data length"), Layout, TEXT("it names inline data its archive does not hold"));
		Layout.NumInlineData = MAX_int32;
		TestRefused(TEXT("inline data longer than its archive, which says what it holds"), Layout, TEXT("it names inline data its archive does not hold"));
		// The archive gives blocks of the inline data ahead of the one it does not hold.
		Layout.InlineData.AddZeroed(3 << 16);
		Layout.bArchiveSaysItsSize = false;
		TestRefused(TEXT("inline data longer than its archive, which does not say what it holds"), Layout, TEXT("its archive does not give it whole"));
	}
	{
		// An archive that says where it ends and does not hold a read to it: the layout's bytes behind
		// that end are there, and are not the layout's to read.
		FLayout Layout = AsStoredLayout;
		Layout.SaidEnd = static_cast<int64>(sizeof(int32)) + Layout.InlineData.Num();
		TestRefused(TEXT("an archive that ends between the inline data and the payload count"), Layout, TEXT("its archive does not give it whole"));
		Layout.SaidEnd += 2;
		TestRefused(TEXT("an archive that ends inside the payload count"), Layout, TEXT("its archive does not give it whole"));
		const int64 NumSaved = SaveLayout(Layout, Owner).Num();
		// The image's length the layout names behind its ranges.
		const int64 StoredLengthSize = static_cast<int64>(sizeof(Layout.ImageSize));
		Layout.SaidEnd = NumSaved - StoredLengthSize - Layout.NumRanges * StoredRangeSize - 2;
		TestRefused(TEXT("an archive that ends inside the range count"), Layout, TEXT("its archive does not give it whole"));
		Layout.SaidEnd = NumSaved - StoredLengthSize - StoredRangeSize;
		TestRefused(TEXT("an archive that ends inside the range table"), Layout, TEXT("its archive does not give it whole"));
		Layout.SaidEnd = NumSaved - StoredLengthSize - 1;
		TestRefused(TEXT("an archive that ends one byte ahead of the range table's last"), Layout, TEXT("its archive does not give it whole"));
		Layout.SaidEnd = NumSaved - 1;
		TestRefused(TEXT("an archive that ends one byte ahead of the image's length's last"), Layout, TEXT("its archive does not give it whole"));
	}
	{
		// The image as two payloads and no inline data, its ranges as stated; as one payload and no inline data; then
		// inline data and no payload; then nothing at all, the image of no bytes, which stands.
		const int32 Half = Bytes.Num() / 2;
		FLayout Layout = AsStoredLayout;
		Layout.InlineData.Reset();
		Layout.Payloads.Reset();
		Layout.Payloads.Add(TArray<uint8>(TConstArrayView<uint8>(Bytes).Left(Half)));
		Layout.Payloads.Add(TArray<uint8>(TConstArrayView<uint8>(Bytes).RightChop(Half)));
		Layout.Ranges.Reset();
		Layout.Ranges.Add(FDNA3StoredRange{0, 0, 0});
		Layout.Ranges.Add(FDNA3StoredRange{static_cast<uint64>(Half), 0, 1});
		Layout.NumInlineData = 0;
		Layout.NumPayloads = 2;
		Layout.NumRanges = 2;
		const TCHAR* const Neither = TEXT("it holds inline data without payloads, or payloads or ranges without inline data");
		TestRefused(TEXT("an image of two payloads and no inline data"), Layout, Neither);
		Layout.Payloads.Reset();
		Layout.Payloads.Add(Bytes);
		Layout.Ranges.Reset();
		Layout.Ranges.Add(FDNA3StoredRange{0, 0, 0});
		Layout.NumPayloads = 1;
		Layout.NumRanges = 1;
		TestRefused(TEXT("an image of one payload and no inline data"), Layout, Neither);
		Layout.InlineData = AsStoredLayout.InlineData;
		Layout.NumInlineData = AsStoredLayout.NumInlineData;
		Layout.Payloads.Reset();
		Layout.Ranges.Reset();
		Layout.Ranges.Add(FDNA3StoredRange{0, 0, INDEX_NONE});
		Layout.NumPayloads = 0;
		TestRefused(TEXT("inline data and no payload"), Layout, Neither);
		Layout.InlineData.Reset();
		Layout.NumInlineData = 0;
		Layout.Ranges.Reset();
		Layout.NumRanges = 0;
		Layout.ImageSize = 0;
		bool bError = false;
		const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(Layout, Owner, Latest, bError);
		TestTrue(TEXT("no inline data, no payload and no range: the image of no bytes stands"), !bError && BulkData->GetLoadError().IsEmpty() && HoldsNothing(*BulkData));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.NumPayloads = -1;
		TestRefused(TEXT("a negative payload count"), Layout, TEXT("it names more payloads than a stored layout gives"));
		Layout.NumPayloads = static_cast<int32>(dna3::kMaxNumLODs) + 1;
		TestRefused(TEXT("a payload count past a LOD each"), Layout, TEXT("it names more payloads than a stored layout gives"));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.NumRanges = -1;
		TestRefused(TEXT("a negative range count"), Layout, TEXT("it names more ranges than a stored layout gives"));
		Layout.NumRanges = MAX_int32;
		TestRefused(TEXT("a range count past the ceiling"), Layout, TEXT("it names more ranges than a stored layout gives"));
		Layout.NumRanges = 1 << 20;
		TestRefused(TEXT("more ranges named than the archive holds"), Layout, TEXT("its archive does not give it whole"));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.Ranges[0].ImageOffset = 8;
		TestRefused(TEXT("a first range past the image's first byte"), Layout, TEXT("its ranges do not start at the image's first byte"));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.Ranges[2].ImageOffset = Layout.Ranges[1].ImageOffset;
		TestRefused(TEXT("two ranges of the same bytes"), Layout, TEXT("its ranges do not ascend to the image's last byte"));
		Layout = AsStoredLayout;
		Layout.Ranges.Last().ImageOffset = MAX_uint64 - 7;
		TestRefused(TEXT("a range past the image's end"), Layout, TEXT("its ranges do not ascend to the image's last byte"));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.Ranges[1].Payload = AsStoredLayout.Payloads.Num();
		TestRefused(TEXT("a range of the LOD past the last payload's"), Layout, TEXT("a range names a payload it does not hold"));
		Layout.Ranges[1].Payload = FDNA3StoredRange::NoBytes - 1;
		TestRefused(TEXT("a range of the payload number below NoBytes"), Layout, TEXT("a range names a payload it does not hold"));
		Layout.Ranges[1].Payload = FDNA3StoredRange::NoBytes;
		TestRefused(TEXT("a range with no bytes over bytes its payload holds"), Layout, TEXT("its ranges do not take every byte of its inline data and payloads"));
		Layout.Ranges[1].Payload = MIN_int32;
		TestRefused(TEXT("a range of the lowest payload number there is"), Layout, TEXT("a range names a payload it does not hold"));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.Ranges[1].PayloadOffset += 8;
		TestRefused(TEXT("a gap ahead of a range in its payload"), Layout, TEXT("a range does not start where the range ahead of it in its payload ends"));
		Layout.Ranges[1].PayloadOffset = MAX_uint64;
		TestRefused(TEXT("a range at the highest payload offset there is"), Layout, TEXT("a range does not start where the range ahead of it in its payload ends"));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.Payloads[InnerPayload].SetNum(Layout.Payloads[InnerPayload].Num() - 8);
		TestRefused(TEXT("a payload shorter than its ranges"), Layout, TEXT("a range runs past its payload's end"));
	}
	{
		FLayout Layout = AsStoredLayout;
		Layout.ImageSize = AsStoredLayout.ImageSize - 1;
		TestRefused(TEXT("an image's length short of what its inline data and payloads hold"), Layout, TEXT("its inline data and payloads hold more bytes than its image"));
		Layout.ImageSize = static_cast<int64>(MAX_int32) + 1;
		TestRefused(TEXT("an image's length past what this build loads"), Layout, TEXT("the image is longer than one this build loads"));
		// The last range runs to the image's end: a longer image lengthens it past what its payload holds.
		Layout.ImageSize = AsStoredLayout.ImageSize + 8;
		TestRefused(TEXT("an image's length past its last range's bytes"), Layout, TEXT("a range runs past its payload's end"));
	}
	// What the manifest says the layout's load reads none of: it admits each layout below, and a game's load refuses it
	// by the streaming load's own verdict over the first inline range it is handed, or by GateUnitExtents behind it.
	const FString CorruptManifest = FString::Printf(TEXT("the stored image fails the load gates (Header, IndexTable): %hs; import or convert the asset again"),
		dna3::statusName(dna3::Status::CorruptManifest));
	const FString RequiredNotHeld = TEXT("the stored image's first inline range does not hold its fragments' Required units whole; import or convert the asset again");
	// Each refusal's line names the transient asset the load ran on: counted, the asset's name unknown ahead.
	AddExpectedErrorPlain(TEXT(": ") + CorruptManifest, EAutomationExpectedErrorFlags::Contains, 5);
	AddExpectedErrorPlain(TEXT(": ") + RequiredNotHeld, EAutomationExpectedErrorFlags::Contains, 1);
	const auto TestRefusedByTheLoad = [this, Owner, Latest](const TCHAR* What, const FLayout& Layout)
	{
		bool bError = true;
		const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(Layout, Owner, Latest, bError);
		TestTrue(*FString::Printf(TEXT("%s: the layout's load admits it"), What), !bError && BulkData->GetLoadError().IsEmpty());
		TestFalse(*FString::Printf(TEXT("%s: a game's load of it hands out no image"), What), FDNA3AssetTestSeam::LoadStreamed(BulkData).IsValid());
	};
	{
		// The image as inline data that ends inside the manifest and one payload of the rest: the load is handed a cut
		// manifest.
		FLayout Layout = AsStoredLayout;
		const int32 InTheManifest = ManifestLength(Bytes) - 64;
		Layout.InlineData = TConstArrayView<uint8>(Bytes).Left(InTheManifest);
		Layout.Payloads.Reset();
		Layout.Payloads.Add(TArray<uint8>(TConstArrayView<uint8>(Bytes).RightChop(InTheManifest)));
		Layout.Ranges.Reset();
		Layout.Ranges.Add(FDNA3StoredRange{0, 0, INDEX_NONE});
		Layout.Ranges.Add(FDNA3StoredRange{static_cast<uint64>(InTheManifest), 0, 0});
		Layout.NumInlineData = InTheManifest;
		Layout.NumPayloads = 1;
		Layout.NumRanges = 2;
		TestRefusedByTheLoad(TEXT("inline data shorter than the manifest, CorruptManifest"), Layout);
	}
	{
		// The stored layout's inline data is its first range: the manifest, then the Required units, the descriptor last:
		// a good image whose last inline unit is a Required one loads, every Required unit Ready.
		const uint64 InlineDataLength = static_cast<uint64>(AsStoredLayout.InlineData.Num());
		const TArray<FUnitExtent> Extents = ExtentsOf(Bytes);
		const FUnitExtent* Descriptor = Extents.FindByPredicate([](const FUnitExtent& Extent) { return Extent.Entry.type == dna3::units::descriptor; });
		if (!TestNotNull(TEXT("the descriptor unit's extent"), Descriptor))
		{
			return false;
		}
		if (!TestTrue(TEXT("the stored layout's inline data is its first range, of more than sixteen bytes, and ends with the descriptor unit"),
			InlineDataLength > 16 && AsStoredLayout.Ranges[1].ImageOffset == InlineDataLength && AsStoredLayout.Ranges[1].Payload != INDEX_NONE
			&& Descriptor->Offset + Descriptor->Entry.size == InlineDataLength && Descriptor->Offset > static_cast<uint64>(ManifestLength(Bytes))))
		{
			return false;
		}
		{
			bool bError = true;
			const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(AsStoredLayout, Owner, Latest, bError);
			const TSharedPtr<const FDNA3Image> Streamed = bError ? nullptr : FDNA3AssetTestSeam::LoadStreamed(BulkData);
			TestTrue(TEXT("a game's load of the stored layout, its last inline unit the Required descriptor, hands out its image, every Required unit Ready"),
				Streamed.IsValid() && Streamed->IsStreamed() && HoldsTheInlineUnitsAlone(Streamed->TryLock()));
		}
		{
			// Range 0 cut ahead of the descriptor, which a second inline range holds: the load is handed a manifest every gate
			// passes and a prefix that holds the descriptor in no byte.
			FLayout Layout = AsStoredLayout;
			Layout.Ranges.Insert(FDNA3StoredRange{Descriptor->Offset, Descriptor->Offset, INDEX_NONE}, 1);
			Layout.NumRanges = Layout.Ranges.Num();
			TestRefusedByTheLoad(TEXT("a descriptor unit in the second inline range, by GateUnitExtents"), Layout);
		}
		FLayout Layout = AsStoredLayout;
		bool bNamed = Layout.Place(dna3::units::descriptor, InlineDataLength, 8);
		TestRefusedByTheLoad(TEXT("a descriptor unit placed in a payload, CorruptManifest"), Layout);
		bNamed &= Layout.Place(dna3::units::descriptor, MAX_uint64 - 63, 8);
		TestRefusedByTheLoad(TEXT("a descriptor unit placed ahead of the image's first byte, CorruptManifest"), Layout);
		bNamed &= Layout.Place(dna3::units::descriptor, InlineDataLength - 8, 16);
		TestRefusedByTheLoad(TEXT("a descriptor unit that starts in the inline data and runs past it, CorruptManifest"), Layout);
		bNamed &= Layout.Place(dna3::units::descriptor, 0, InlineDataLength);
		bNamed &= Layout.Place(dna3::units::fragmentMetadata, 0, InlineDataLength);
		TestRefusedByTheLoad(TEXT("a metadata and a descriptor unit that each lie in the inline data and together name more bytes than it holds, CorruptManifest"), Layout);
		TestTrue(TEXT("the manifest the inline data starts with names a metadata and a descriptor unit"), bNamed);
	}

	for (const int32 Above : {Latest + 1, Latest + 2})
	{
		const FString Sentence = FString::Printf(TEXT("the asset is stored in layout %d and this build reads layout %d; import or convert the asset again"), Above, Latest);
		bool bError = false;
		const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(AsStoredLayout, Owner, Above, bError);
		TestTrue(*FString::Printf(TEXT("layout %d: refused with its own sentence, the archive in error, nothing held"), Above), bError && BulkData->GetLoadError() == Sentence && HoldsNothing(*BulkData));

		// The asset of such a load: UObject's own, then bytes of a layout this build does not know.
		TArray<uint8> Saved;
		{
			FMemoryWriter Writer(Saved, true);
			FObjectAndNameAsStringProxyArchive Saving(Writer, false);
			Owner->UObject::Serialize(Saving);
			int32 Unknown = 0x5A5A5A5A;
			Saving << Unknown;
		}
		UDNA3Asset* Newer = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		AddExpectedErrorPlain(Newer->GetPathName() + TEXT(": ") + Sentence, EAutomationExpectedErrorFlags::Contains, 1);
		bool bLoadError = false;
		{
			FMemoryReader Reader(Saved, true);
			FCustomVersionContainer Versions = FCurrentCustomVersions::GetAll();
			Versions.SetVersion(FDNA3AssetCustomVersion::GUID, Above, TEXT("DNA3AssetVersion"));
			Reader.SetCustomVersions(Versions);
			FObjectAndNameAsStringProxyArchive Loading(Reader, false);
			Newer->Serialize(Loading);
			bLoadError = Loading.IsError();
		}
		TestTrue(*FString::Printf(TEXT("layout %d: the asset of the load sets its archive in error, reads no schema fingerprint and hands out no image, its one line the layout's sentence, which sends to an import"), Above),
			bLoadError && !Newer->GetSchemaFingerprint().IsSet() && !Newer->GetImage().IsValid() && FDNA3AssetTestSeam::GetBulkData(*Newer)->GetImageSize() == 0);
		FDataValidationContext Context;
		TestTrue(*FString::Printf(TEXT("layout %d: data validation fails on it"), Above), Newer->IsDataValid(Context) == EDataValidationResult::Invalid);
		Newer->MarkAsGarbage();
	}
	Owner->MarkAsGarbage();
	return true;
}

// A stored layout whose range boundary cuts a unit that is not inline, its bytes as stated otherwise: every boundary of
// the stored layout of an image of three LODs and of the Runtime layout of a rig holding units no rig reads, moved by
// one byte into the unit it borders on either side - a range ending inside a unit, a range starting inside one, between
// the inline data and a payload, between two payloads that hold bytes, between a payload and a range with no bytes.
// The layout's load admits each; a game's load refuses each with its one line, hands out no image and leaves the bulk
// data as it was. Each layout cut again at its own boundaries is the one Create made, byte for byte, and a game's load
// hands out its image.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAStoredLayoutThatCutsAUnitIsRefused,
	"RigLogic5.DNA3.Asset.AStoredLayoutWhoseRangeCutsAUnitIsRefusedByTheLoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAStoredLayoutThatCutsAUnitIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	struct FStored
	{
		const TCHAR* Name;
		TArray<uint8> Bytes;
		TSharedPtr<FDNA3ImageBulkData> Layout;
	};
	TArray<FStored> Stored;
	{
		const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
		const TSharedPtr<FDNA3Image> Whole = Bytes.IsEmpty() ? nullptr : FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes)).Image;
		Stored.Add(FStored{TEXT("three LODs"), Bytes, Whole.IsValid() ? FDNA3ImageBulkData::Create(*Whole) : nullptr});
	}
	{
		const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
		Stored.Add(FStored{TEXT("Runtime"), Rig.Image.IsValid() ? TArray<uint8>(Rig.Image->GetBytes()) : TArray<uint8>(),
			Rig.Image.IsValid() ? FDNA3ImageBulkData::Create(*Rig.Image, EDNA3CookedContent::Runtime) : nullptr});
	}
	for (const FStored& Each : Stored)
	{
		if (!TestTrue(*FString::Printf(TEXT("%s: the stored layout is created, of more than one range"), Each.Name), Each.Layout.IsValid() && Each.Layout->GetRanges().Num() > 1))
		{
			return false;
		}
	}
	UDNA3Asset* Owner = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const int32 Latest = FDNA3AssetCustomVersion::LatestVersion;

	struct FCut
	{
		FString What;
		FLayout Layout;
	};
	TArray<FCut> Cuts;
	bool bEnding = false;
	bool bStarting = false;
	bool bInlineAndHeld = false;
	bool bTwoHeld = false;
	bool bHeldAndNoBytes = false;
	for (const FStored& Each : Stored)
	{
		const FLayout AsStored(*Each.Layout);
		const TArray<FUnitExtent> Extents = ExtentsOf(Each.Bytes);
		{
			bool bError = true;
			const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(MoveBoundary(AsStored, Each.Bytes, 1, AsStored.Ranges[1].ImageOffset), Owner, Latest, bError);
			const FLayout Again(*BulkData);
			bool bAsCreated = !bError && HoldSameBytes(Again.InlineData, AsStored.InlineData) && SameRanges(Again.Ranges, AsStored.Ranges) && Again.Payloads.Num() == AsStored.Payloads.Num();
			for (int32 Payload = 0; bAsCreated && Payload < Again.Payloads.Num(); ++Payload)
			{
				bAsCreated = HoldSameBytes(Again.Payloads[Payload], AsStored.Payloads[Payload]);
			}
			TestTrue(*FString::Printf(TEXT("%s: the layout cut again at its own boundaries is the one Create made, byte for byte, and a game's load hands out its image"), Each.Name),
				bAsCreated && FDNA3AssetTestSeam::LoadStreamed(BulkData).IsValid());
		}
		for (int32 Boundary = 1; Boundary < AsStored.Ranges.Num(); ++Boundary)
		{
			const uint64 Start = AsStored.Ranges[Boundary].ImageOffset;
			const uint64 Ahead = AsStored.Ranges[Boundary - 1].ImageOffset;
			const uint64 Behind = Boundary + 1 < AsStored.Ranges.Num() ? AsStored.Ranges[Boundary + 1].ImageOffset : static_cast<uint64>(AsStored.ImageSize);
			const int32 Payloads[] = {AsStored.Ranges[Boundary - 1].Payload, AsStored.Ranges[Boundary].Payload};
			const auto Holds = [](int32 Payload) { return Payload != FDNA3StoredRange::NoBytes; };
			const FUnitExtent* Before = Extents.FindByPredicate([Start](const FUnitExtent& Extent) { return Extent.Offset + static_cast<uint64>(Extent.Entry.size) == Start; });
			const FUnitExtent* After = Extents.FindByPredicate([Start](const FUnitExtent& Extent) { return Extent.Offset >= Start; });
			const auto Cut = [&](const TCHAR* How, uint64 At, bool& bOutSeen)
			{
				if (!TestTrue(*FString::Printf(TEXT("%s: range %d moved to byte %llu stays between the ranges around it"), Each.Name, Boundary, static_cast<unsigned long long>(At)), Ahead < At && At < Behind))
				{
					return;
				}
				Cuts.Add(FCut{FString::Printf(TEXT("%s: range %d (payload %d behind payload %d) %s"), Each.Name, Boundary, Payloads[1], Payloads[0], How), MoveBoundary(AsStored, Each.Bytes, Boundary, At)});
				bOutSeen = true;
				bInlineAndHeld |= (Payloads[0] == INDEX_NONE && Payloads[1] >= 0) || (Payloads[1] == INDEX_NONE && Payloads[0] >= 0);
				bTwoHeld |= Payloads[0] >= 0 && Payloads[1] >= 0;
				bHeldAndNoBytes |= (Payloads[0] >= 0 && !Holds(Payloads[1])) || (Payloads[1] >= 0 && !Holds(Payloads[0]));
			};
			if (Before != nullptr && !FDNA3ImageTestSeam::IsInlineUnit(Before->Entry.type))
			{
				Cut(TEXT("starting one byte inside the unit ahead of it"), Start - 1, bStarting);
			}
			if (After != nullptr && !FDNA3ImageTestSeam::IsInlineUnit(After->Entry.type))
			{
				Cut(TEXT("starting one byte inside the unit it starts with: the range ahead ends inside it"), After->Offset + 1, bEnding);
			}
		}
	}
	if (!TestTrue(TEXT("the boundaries moved end a range inside a unit and start one inside a unit, between the inline data and a payload, two payloads that hold bytes, and a payload and a range with no bytes"),
		bEnding && bStarting && bInlineAndHeld && bTwoHeld && bHeldAndNoBytes && Cuts.Num() > 0))
	{
		Owner->MarkAsGarbage();
		return false;
	}
	// Each refusal's line names the transient asset the load ran on: counted, the asset's name unknown ahead.
	AddExpectedErrorPlain(TEXT(": the stored image's layout does not hold each unit that is not inline whole in one range; import or convert the asset again"),
		EAutomationExpectedErrorFlags::Contains, Cuts.Num());
	for (const FCut& Each : Cuts)
	{
		bool bError = true;
		const TSharedRef<FDNA3ImageBulkData> BulkData = LoadLayout(Each.Layout, Owner, Latest, bError);
		TestTrue(*FString::Printf(TEXT("%s: the layout's load admits it"), *Each.What), !bError && BulkData->GetLoadError().IsEmpty());
		const FLayout Was(*BulkData);
		const int32 FirstInlineRangeWas = BulkData->GetFirstInlineRange().Num();
		TestFalse(*FString::Printf(TEXT("%s: a game's load of it hands out no image"), *Each.What), FDNA3AssetTestSeam::LoadStreamed(BulkData).IsValid());
		const FLayout After(*BulkData);
		bool bAsItWas = HoldSameBytes(After.InlineData, Was.InlineData) && SameRanges(After.Ranges, Was.Ranges) && After.ImageSize == Was.ImageSize
			&& After.Payloads.Num() == Was.Payloads.Num() && BulkData->GetFirstInlineRange().Num() == FirstInlineRangeWas && BulkData->GetLoadError().IsEmpty();
		for (int32 Payload = 0; bAsItWas && Payload < After.Payloads.Num(); ++Payload)
		{
			bAsItWas = HoldSameBytes(After.Payloads[Payload], Was.Payloads[Payload]);
		}
		TestTrue(*FString::Printf(TEXT("%s: the refusal leaves the bulk data as it was, byte for byte"), *Each.What), bAsItWas);
	}
	Owner->MarkAsGarbage();
	return true;
}

// The layout of a package Create did not write, which its load admits: the image's first payload range moved into the inline
// data, a range of units of no inline type there. Its release gives range 0 no byte and leaves the moved range - its bytes
// and its PayloadOffset - and every payload's range as the twin layout nothing was released of holds them. Over it a read
// of range 0 answers Failed; a load handed the twin's first inline range holds every Required unit from those bytes, so
// their fetch answers Done reading nothing; and a fetch of every unit, behind the inline units fetched ahead of the
// release, brings what it brings over the twin, Done, past the unit layout gate.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAReleaseLeavesARangeOfAnotherTypeAsItStands,
	"RigLogic5.DNA3.Asset.AReleaseOfTheInlineDataLeavesARangeHoldingAUnitOfAnotherTypeAsItStands",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAReleaseLeavesARangeOfAnotherTypeAsItStands::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const TSharedPtr<FDNA3Image> Whole = Bytes.IsEmpty() ? nullptr : FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes)).Image;
	const TSharedPtr<FDNA3ImageBulkData> StoredLayout = Whole.IsValid() ? FDNA3ImageBulkData::Create(*Whole) : nullptr;
	// Range 0 ends where the inline data does: it is the one inline range.
	if (!TestTrue(TEXT("the stored layout's one inline range is range 0, and range 1 starts a payload"), StoredLayout.IsValid() && StoredLayout->GetRanges().Num() > 2
		&& StoredLayout->GetRanges()[1].Payload != INDEX_NONE && StoredLayout->GetRanges()[1].PayloadOffset == 0u
		&& StoredLayout->GetRanges()[1].ImageOffset == static_cast<uint64>(StoredLayout->GetInlineData().Num())))
	{
		return false;
	}
	FLayout Mixed(*StoredLayout);
	const FDNA3StoredRange Moved = Mixed.Ranges[1];
	const int32 MovedSize = static_cast<int32>(Mixed.Ranges[2].ImageOffset - Moved.ImageOffset);
	TArray<uint8>& From = Mixed.Payloads[Moved.Payload];
	Mixed.InlineData.Append(From.GetData(), MovedSize);
	From.RemoveAt(0, MovedSize);
	for (FDNA3StoredRange& Range : Mixed.Ranges)
	{
		if (Range.Payload == Moved.Payload && Range.ImageOffset > Moved.ImageOffset)
		{
			Range.PayloadOffset -= static_cast<uint64>(MovedSize);
		}
	}
	Mixed.Ranges[1] = FDNA3StoredRange{Moved.ImageOffset, Moved.ImageOffset, INDEX_NONE};
	Mixed.NumInlineData = Mixed.InlineData.Num();

	UDNA3Asset* Owner = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	bool bError = true;
	bool bTwinError = true;
	const TSharedRef<FDNA3ImageBulkData> Released = LoadLayout(Mixed, Owner, FDNA3AssetCustomVersion::LatestVersion, bError);
	const TSharedRef<FDNA3ImageBulkData> Twin = LoadLayout(Mixed, Owner, FDNA3AssetCustomVersion::LatestVersion, bTwinError);
	Owner->MarkAsGarbage();
	if (!TestTrue(TEXT("the load admits the layout whose inline data holds a range of units of no inline type"),
		!bError && !bTwinError && Released->GetLoadError().IsEmpty() && Twin->GetLoadError().IsEmpty() && Released->GetRanges()[1].Payload == INDEX_NONE))
	{
		return false;
	}

	const TArray<uint8> Manifest(Twin->GetFirstInlineRange());
	const n2io::UnitTypeFilter InlineUnits = dna3::filters::presets::required();
	const auto Fetches = [](FDNA3Image& Image, const n2io::ImageFilter* Filter, EStatus Answer)
	{
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image.TryLockToFetch();
		const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
		Locked.ExpectFetch(Fetched).Fetch(Filter, Fetched);
		return Fetched.IsCompleted() && Locked.Commit() == Answer;
	};
	const TSharedPtr<FDNA3Image> OverReleased = FDNA3ImageTestSeam::Load(Manifest, MakeUnique<FDNA3BulkByteSource>(Released)).Image;
	const TSharedPtr<FDNA3Image> OverTwin = FDNA3ImageTestSeam::Load(Manifest, MakeUnique<FDNA3BulkByteSource>(Twin)).Image;
	const bool bInlineAhead = OverReleased.IsValid() && OverTwin.IsValid() && Fetches(*OverReleased, &InlineUnits, EStatus::Done) && Fetches(*OverTwin, &InlineUnits, EStatus::Done);
	const TArray<uint8> InlineData(Released->GetInlineData());
	Released->ReleaseInlineData();
	const TConstArrayView<FDNA3StoredRange> Ranges = Released->GetRanges();
	const TConstArrayView<FDNA3StoredRange> TwinRanges = Twin->GetRanges();
	bool bTheRestStands = Ranges.Num() == TwinRanges.Num();
	for (int32 Index = 1; bTheRestStands && Index < Ranges.Num(); ++Index)
	{
		bTheRestStands = Ranges[Index].ImageOffset == TwinRanges[Index].ImageOffset && Ranges[Index].PayloadOffset == TwinRanges[Index].PayloadOffset
			&& Ranges[Index].Payload == TwinRanges[Index].Payload;
	}
	TestTrue(TEXT("the release gives range 0 no byte, leaves every other range as the twin holds it and the inline data's bytes to the end of the range that stands, and no first inline range"),
		bInlineAhead && Ranges[0].Payload == FDNA3StoredRange::NoBytes && bTheRestStands && HoldSameBytes(Released->GetInlineData(), InlineData) && Released->GetFirstInlineRange().Num() == 0);

	{
		struct FAnswer
		{
			n2io::ReadResult Result;
			int32 NumCalls = 0;
		};
		FAnswer Answer;
		TArray<uint8> Buffer;
		Buffer.Init(0xCD, FMath::Min(Manifest.Num(), 64));
		FDNA3BulkByteSource Source(Released);
		Source.readAsync(0u, reinterpret_cast<char*>(Buffer.GetData()), static_cast<std::size_t>(Buffer.Num()), [](void* UserData, n2io::ReadResult Result)
			{
				FAnswer* Answered = static_cast<FAnswer*>(UserData);
				Answered->Result = Result;
				++Answered->NumCalls;
			}, &Answer, n2io::CancelToken());
		bool bUnwritten = true;
		for (const uint8 Byte : Buffer)
		{
			bUnwritten = bUnwritten && Byte == 0xCD;
		}
		TestTrue(TEXT("a read of range 0 from the released layout's source answers Failed inside the call and writes nothing"),
			Buffer.Num() > 0 && Answer.NumCalls == 1 && Answer.Result.status == EStatus::Failed && Answer.Result.bytesRead == 0u && bUnwritten);
	}
	const TSharedPtr<FDNA3Image> Fresh = FDNA3ImageTestSeam::Load(Manifest, MakeUnique<FDNA3BulkByteSource>(Released)).Image;
	const bool bRequiredDone = Fresh.IsValid() && Fetches(*Fresh, &InlineUnits, EStatus::Done);
	const FDNA3ReadCount FreshCount = Fresh.IsValid() ? FDNA3ImageTestSeam::GetReadCount(*Fresh) : FDNA3ReadCount();
	TestTrue(TEXT("a load over the released layout handed the first inline range holds every Required unit from it: their fetch answers Done and reads nothing from the source"),
		bRequiredDone && FreshCount.NumBytesRead == 0u && FreshCount.NumBytesCopied == 0u);
	const auto FetchesEveryUnit = [&Fetches](FDNA3Image& Image, uint64& OutResidentSize)
	{
		const bool bDone = Fetches(Image, nullptr, EStatus::Done);
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Image.TryLock();
		OutResidentSize = ResidentSizeOf(Locked);
		return bDone && static_cast<bool>(Locked->GetDNA().validate(dna3::ValidationTier::UnitLayout));
	};
	uint64 ReleasedSize = 0;
	uint64 TwinSize = 0;
	const bool bReleasedDone = FetchesEveryUnit(*OverReleased, ReleasedSize);
	const bool bTwinDone = FetchesEveryUnit(*OverTwin, TwinSize);
	TestTrue(TEXT("a fetch of every unit over the released layout brings what it brings over the twin, Done, past the unit layout gate"),
		bReleasedDone && bTwinDone && ReleasedSize == TwinSize && ReleasedSize > 0u);
	return true;
}

// A stored layout its load refuses, read by the linker of a package that holds two assets. The one the
// saved file holds first is changed ahead of the load: its range count to one below zero, which the load
// refuses ahead of the table, the export's bytes behind the count unread; a range of it to a payload the
// layout does not hold, which the load refuses with the export read whole; and its inline data's length to every
// byte the file has left, which is more than its export has. Each package loads with that asset, which
// stores nothing, hands out no image and says the layout's sentence, logged once, and with the asset
// behind it as it was saved: the refusal leaves the linker at the refused export's end and in no error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetARefusedLayoutLoadsFromItsPackage,
	"RigLogic5.DNA3.Asset.APackageWhoseStoredLayoutIsRefusedLoadsWithItsAssetRefused",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetARefusedLayoutLoadsFromItsPackage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const TArray<uint8> SecondBytes = AuthorLODImageBytes(*this, 2u);
	if (Bytes.IsEmpty() || SecondBytes.IsEmpty() || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
	{
		return false;
	}
	// A stored layout's inline data and its range table as a save writes them: each its count, then what it counts.
	struct FSaved
	{
		TArray<uint8> InlineData;
		TArray<uint8> Table;
	};
	const auto SaveStoredLayout = [](TConstArrayView<uint8> ImageBytes, FSaved& OutSaved)
	{
		const TSharedPtr<FDNA3Image> Whole = FDNA3ImageTestSeam::Load(TArray<uint8>(ImageBytes)).Image;
		const TSharedPtr<FDNA3ImageBulkData> StoredLayout = Whole.IsValid() ? FDNA3ImageBulkData::Create(*Whole) : nullptr;
		if (!StoredLayout.IsValid())
		{
			return false;
		}
		FMemoryWriter InlineDataWriter(OutSaved.InlineData);
		TArray<uint8> InlineData(StoredLayout->GetInlineData());
		InlineDataWriter << InlineData;
		FMemoryWriter TableWriter(OutSaved.Table);
		int32 NumRanges = StoredLayout->GetRanges().Num();
		TableWriter << NumRanges;
		for (FDNA3StoredRange Range : StoredLayout->GetRanges())
		{
			TableWriter << Range.ImageOffset;
			TableWriter << Range.PayloadOffset;
			TableWriter << Range.Payload;
		}
		return true;
	};
	FSaved Saved[2];
	if (!TestTrue(TEXT("the stored layouts of the two images are created"), SaveStoredLayout(Bytes, Saved[0]) && SaveStoredLayout(SecondBytes, Saved[1])))
	{
		return false;
	}
	// The word of the asset the file holds first that is changed.
	enum class EWord
	{
		RangeCount,
		RangePayload,
		InlineDataLength
	};
	struct FCase
	{
		const TCHAR* Name;
		const TCHAR* What;
		EWord Word;
		const TCHAR* Fault;
	};
	const FCase Cases[] = {
		{TEXT("RefusedRangeCount"), TEXT("a range count below zero"), EWord::RangeCount, TEXT("it names more ranges than a stored layout gives")},
		{TEXT("RefusedRangePayload"), TEXT("a range of a payload the layout does not hold"), EWord::RangePayload, TEXT("a range names a payload it does not hold")},
		{TEXT("RefusedInlineDataLength"), TEXT("inline data of every byte the file has left"), EWord::InlineDataLength, TEXT("it names inline data its archive does not hold")},
	};
	for (const FCase& Case : Cases)
	{
		// Which of the two assets the file holds first: its export is read first.
		int32 First = 0;
		const auto ChangeTheFirst = [&Saved, &Case, &First](TArray<uint8>& File)
		{
			const int32 Tables[2] = {FindOnce(File, Saved[0].Table), FindOnce(File, Saved[1].Table)};
			const int32 InlineOffsets[2] = {FindOnce(File, Saved[0].InlineData), FindOnce(File, Saved[1].InlineData)};
			if (Tables[0] == INDEX_NONE || Tables[1] == INDEX_NONE || InlineOffsets[0] == INDEX_NONE || InlineOffsets[1] == INDEX_NONE)
			{
				return false;
			}
			First = Tables[1] < Tables[0] ? 1 : 0;
			int32 Offset = Tables[First];
			int32 Value = -1;
			if (Case.Word == EWord::RangePayload)
			{
				// The first range's payload, behind the count and the range's two offsets.
				Offset += static_cast<int32>(sizeof(int32) + 2 * sizeof(uint64));
				Value = 99;
			}
			else if (Case.Word == EWord::InlineDataLength)
			{
				Offset = InlineOffsets[First];
				Value = File.Num() - Offset - static_cast<int32>(sizeof(int32));
			}
			FMemory::Memcpy(File.GetData() + Offset, &Value, sizeof(Value));
			return true;
		};
		FStreamedAsset Stored;
		// The load logs the one line, under the path name of whichever of the two assets the file holds first.
		const FString Sentence = FString::Printf(TEXT("the stored image's layout is refused: %s; import or convert the asset again"), Case.Fault);
		AddExpectedErrorPlain(Sentence, EAutomationExpectedErrorFlags::Contains, 1);
		if (!Stored.Store(*this, Case.Name, Bytes, ChangeTheFirst, SecondBytes))
		{
			return false;
		}
		const UDNA3Asset* Refused = First == 0 ? Stored.Asset : Stored.Second;
		const UDNA3Asset* Behind = First == 0 ? Stored.Second : Stored.Asset;
		const TArray<uint8>& BehindBytes = First == 0 ? SecondBytes : Bytes;
		TestTrue(*FString::Printf(TEXT("%s: the package loads with its asset, which stores nothing and hands out no image"), Case.What),
			HoldsNothing(*FDNA3AssetTestSeam::GetBulkData(*Refused)) && !Refused->GetImage().IsValid());
		TestTrue(*FString::Printf(TEXT("%s: the asset says the layout's sentence"), Case.What), FDNA3AssetTestSeam::GetBulkData(*Refused)->GetLoadError() == Sentence);
		const TSharedRef<const FDNA3ImageBulkData> BehindBulkData = FDNA3AssetTestSeam::GetBulkData(*Behind);
		TOptional<TArray<uint8>> PutTogether;
		TestTrue(*FString::Printf(TEXT("%s: the asset behind it in the file stores its image as it was saved"), Case.What),
			BehindBulkData->GetLoadError().IsEmpty() && (PutTogether = FDNA3AssetTestSeam::ReadWhole(BehindBulkData)).IsSet() && HoldSameBytes(*PutTogether, BehindBytes));
		TestTrue(*FString::Printf(TEXT("%s: and hands it out"), Case.What), Behind->GetImage().IsValid());
	}
	return true;
}

// What stands between a streamed image and its shared rig, the image's reads held by the test. While the
// one fetch of every unit is in flight there is no rig, the fetch Pending, and a frame's end starts no second
// fetch; a call behind the reads' landing waits for the task behind them and has the rig. A fetch whose reads fail,
// and one whose reads the source answers Cancelled, leave no rig and Failed, one warning logged, and no fetch per call:
// with LOD 0 in use nothing is fetched half a second ahead of the retry delay behind the miss, the one fetch
// is issued again at it, and the rig compiles behind that one. A fetch that brings a unit the unit layout gate refuses
// leaves no rig and the gate's verdict, its sentence logged once, and the asset hands out its image still.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigAStreamedImagesFetch,
	"RigLogic5.RL5.SharedRig.AStreamedImagesFetchStandsBetweenItAndItsRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigAStreamedImagesFetch::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const IConsoleVariable* RetryDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyRetryDelay"));
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the retry delay"), RetryDelay))
	{
		return false;
	}
	if (!TestTrue(TEXT("a retry delay longer than a second"), RetryDelay->GetFloat() > 1.0f))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const int32 BreakingWord = FindBreakingWordPastTheInlineData(Bytes);
	if (!TestTrue(TEXT("a word of a unit past the inline data breaks the unit layout"), BreakingWord != INDEX_NONE))
	{
		return false;
	}
	TArray<uint8> Broken(Bytes);
	FMemory::Memset(Broken.GetData() + BreakingWord, 0xFF, 8);

	// The frame's end behind LOD 0 reported to Asset's residency, which issues its fetch and launches the task behind it: a call
	// waits for that task, so none is made while the source holds its reads.
	const auto IssueFetch = [Rigs](UDNA3Asset& Asset)
	{
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(Asset);
		Residency->KeepAlive(FRL5MeshLOD{0});
		FRL5SharedRigsTestSeam::Advance(*Rigs, FPlatformTime::Seconds());
		return Residency;
	};
	{
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held);
		if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
		{
			return false;
		}
		const TSharedPtr<FRL5Residency> Residency = IssueFetch(*Asset);
		TestTrue(TEXT("the frame's end behind the first LOD reported starts the one fetch and launches the task behind it: no rig, Pending"),
			Residency->HasTaskInFlight() && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending && Held->NumHeld() > 0 && Held->NumFlushes == 1);
		TestTrue(TEXT("a frame's end while it is in flight starts no second one"),
			!Residency->Advance(FPlatformTime::Seconds(), FPlatformTime::Seconds()) && !Residency->IsTaskComplete() && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending && Held->NumFlushes == 1);
		Held->Release([](int32) { return EStatus::Done; });
		TestTrue(TEXT("a call behind the reads' landing waits for the task behind them and has the rig"),
			FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result) && Held->NumFlushes == 1);
		Asset->MarkAsGarbage();
	}
	for (const bool bCancelled : {false, true})
	{
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held);
		if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
		{
			return false;
		}
		const TCHAR* What = bCancelled ? TEXT("a fetch whose reads are answered Cancelled") : TEXT("a fetch whose reads fail");
		AddExpectedErrorPlain(Asset->GetPathName() + (bCancelled ? TEXT(": the DNA3 asset's image did not arrive: the fetch of its units was cancelled") : TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed")),
			EAutomationExpectedErrorFlags::Contains, 1);
		const TSharedPtr<FRL5Residency> Residency = IssueFetch(*Asset);
		TestTrue(*FString::Printf(TEXT("%s: pending while its reads are held"), What), !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending && Held->NumHeld() > 0);
		Held->Release([bCancelled](int32) { return bCancelled ? EStatus::Cancelled : EStatus::Failed; });
		// The miss is taken by this call, between the two times.
		const double Before = FPlatformTime::Seconds();
		TestTrue(*FString::Printf(TEXT("%s: no rig, Failed"), What),
			!FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Failed);
		const double After = FPlatformTime::Seconds();
		TestTrue(*FString::Printf(TEXT("%s: asked again ahead of the retry delay, the same, with no fetch and no second line"), What),
			!FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Failed && Held->NumFlushes == 1 && Held->NumHeld() == 0);
		{
			Rigs->GetResidency(*Asset)->KeepAlive(FRL5MeshLOD{0});
			EndFrames(*Asset, Before + RetryDelay->GetFloat() - 0.5);
			const bool bWaits = Held->NumFlushes == 1;
			// One frame's end: the ones behind it would wait for the task behind the held reads.
			FRL5SharedRigsTestSeam::Advance(*Rigs, After + RetryDelay->GetFloat());
			TestTrue(*FString::Printf(TEXT("%s: with LOD 0 in use nothing is fetched half a second ahead of the retry delay behind the miss, and the one fetch is issued again at it"), What),
				bWaits && Held->NumFlushes == 2 && Held->NumHeld() > 0);
			Held->Release([](int32) { return EStatus::Done; });
			EndFrames(*Asset, After + RetryDelay->GetFloat());
			TestTrue(*FString::Printf(TEXT("%s: and the rig compiles behind that one"), What), FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident);
		}
		Asset->MarkAsGarbage();
	}
	{
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = MakeHeldAsset(Rig.Image.ToSharedRef(), Broken, Held);
		if (!TestNotNull(TEXT("an asset hands out the broken image streamed: its inline data is whole"), Asset))
		{
			return false;
		}
		AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the DNA3 asset's image fails the unit layout gate behind its fetch"), EAutomationExpectedErrorFlags::Contains, 1);
		const TSharedPtr<FRL5Residency> Residency = IssueFetch(*Asset);
		TestTrue(TEXT("a unit the layout gate refuses: pending while its reads are held"), !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending && Held->NumHeld() > 0);
		Held->Release([](int32) { return EStatus::Done; });
		TestTrue(TEXT("a unit the layout gate refuses: a call behind the reads' landing has no rig, Resident, the rig's verdict Ok, nothing in flight"),
			!FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result) && !Residency->HasTaskInFlight());
		TestTrue(TEXT("the asset hands out its image still"), Asset->GetImage().IsValid());
		TestTrue(TEXT("asked again, the shared rigs answer the same, with no second line"),
			!FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result));
		Asset->MarkAsGarbage();
	}
	return true;
}

// A node on a mesh whose asset hands out a streamed image, the image's reads held by the test. The bind
// that finds the asset reports its LOD to it and issues nothing: the frame's end behind it starts the one fetch and
// launches the task behind it, and the node passes the source pose through, bound to no rig, saying the rig is being
// made; a bind and a frame's end while the fetch is in flight start no second one; the reads' landing runs the task, the
// frame's end behind its end takes what it made and asks the node's rebind, and the update behind binds the node, which
// evaluates bit for bit as on the whole image. On an asset whose fetch fails the node is bound to no rig and says the
// image did not arrive.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeSaysWhereItsStreamedImageIs,
	"RigLogic5.RL5.AnimNode.SaysItsStreamedImageIsBeingFetchedAndThatItDidNotArrive",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeSaysWhereItsStreamedImageIs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held);
	FHeldByteSource* HeldNotArriving = nullptr;
	UDNA3Asset* NotArriving = MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, HeldNotArriving);
	TestTrue(TEXT("two assets hand out the image streamed from held sources"), Asset != nullptr && NotArriving != nullptr);
	if (Asset == nullptr || NotArriving == nullptr)
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset;
	Fixture.Mesh->AddAssetUserData(UserData);

	FBindLog Binds;
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const double Now = FApp::GetCurrentTime();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the initialization's bind finds the asset and reports no LOD to it: the frame's end behind it issues and launches nothing"),
		Residency.IsValid() && !Residency->HasTaskInFlight() && Held->NumHeld() == 0 && Held->NumFlushes == 0);
	Fixture.Tick();
	TestTrue(TEXT("the first update's bind reports its LOD and issues nothing"), Held->NumHeld() == 0 && Held->NumFlushes == 0);
	// One frame's end at a time while a read is held: EndFrames waits for the task behind it.
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the frame's end behind it starts the one fetch of every unit and launches the task behind it"),
		Held->NumHeld() > 0 && Held->NumFlushes == 1 && Residency.IsValid() && Residency->HasTaskInFlight());
	Fixture.Tick();
	TestNull(TEXT("while it is in flight the node is bound to no rig"), Fixture.Native()->GetRigInstance());
	TestTrue(TEXT("and its evaluation says the rig is being made"), HasLogged(Binds, TEXT("passing the source pose through: the DNA3 asset's rig is being made")));
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("a bind and a frame's end while the fetch is in flight start no second one"), Held->NumFlushes == 1 && Fixture.Native()->GetRigInstance() == nullptr);

	Held->Release([](int32) { return EStatus::Done; });
	TestTrue(TEXT("the reads' landing runs the task"), WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }));
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	Fixture.Tick();
	TestNotNull(TEXT("the frame's end behind the task's end takes what it made, and the update behind it binds the node"), Fixture.Native()->GetRigInstance());
	EndFrames(*Asset, Now);
	Fixture.Tick();
	TestNotNull(TEXT("the frames' ends behind the take leave the node bound"), Fixture.Native()->GetRigInstance());
	TestTrue(TEXT("and says so"), HasLogged(Binds, TEXT("RigLogic 5 node bound")));
	const float Zero[FAuthoredRig::NumControls] = {0.0f, 0.0f};
	FAnimNodeFixture::FExpected Expected;
	if (!Fixture.Expect(*this, Zero, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("the streamed image, zero controls"), Expected);

	AddExpectedErrorPlain(NotArriving->GetPathName() + TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	UserData->DNA3Asset = NotArriving;
	// The user data's asset changed on a live mesh reaches the node at its anim instance's next initialization.
	Fixture.AnimInstance->InitializeAnimation();
	Fixture.Tick();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("on another asset the LOD the node reports starts that asset's fetch and the node is bound to no rig"), HeldNotArriving->NumFlushes == 1 && HeldNotArriving->NumHeld() > 0 && Fixture.Native()->GetRigInstance() == nullptr);
	HeldNotArriving->Release([](int32) { return EStatus::Failed; });
	EndFrames(*NotArriving, Now);
	Fixture.Tick();
	TestNull(TEXT("behind a fetch that failed the node is bound to no rig"), Fixture.Native()->GetRigInstance());
	TestTrue(TEXT("and says the image did not arrive"), HasLogged(Binds, TEXT("passing the source pose through: the DNA3 asset's image did not arrive")));
	return true;
}

// The frame ends from a node's ask to its first evaluation on a streamed first use: the first update's CacheBones asks
// the rebind, the frame's end behind binds and reports, and its walk launches the task behind the fetch; the test answers
// the reads and waits for the task off any frame; the next frame's end takes the ended first use in its walk, launches
// the unload behind the rig and binds the node behind it, and the component's next update evaluates the rig at the LOD
// asked: two frame ends, no task waited for and no mapping made on the game thread.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAStreamedFirstUseEvaluatesOneFrameEndBehindItsAsk,
	"RigLogic5.RL5.AnimNode.AStreamedFirstUseIsTakenByTheFrameEndBehindItsTasksEndAndEvaluatedInTheFrameBehindIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAStreamedFirstUseEvaluatesOneFrameEndBehindItsAsk::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held);
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset;
	Fixture.Mesh->AddAssetUserData(UserData);

	// The ask: the first update's bind, behind the initialization's that finds the asset and reports no LOD.
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	Fixture.Tick();
	int32 NumFrameEnds = 0;
	FRL5SharedRigsTestSeam::Advance(*Rigs, FApp::GetCurrentTime());
	++NumFrameEnds;
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the frame's end behind the ask starts the one fetch and launches the first use's task"),
		Residency.IsValid() && Residency->HasTaskInFlight() && Held->NumHeld() > 0 && Held->NumFlushes == 1))
	{
		return false;
	}
	Held->Release([](int32) { return EStatus::Done; });
	if (!TestTrue(TEXT("the test waits for the task off any frame"), WaitUntil([&Residency]() { return Residency->IsTaskComplete(); })))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
	++NumFrameEnds;
	TestTrue(TEXT("the frame's end behind the task's end takes it and binds the node behind its walk"),
		!Residency->HasFirstUseInFlight() && Residency->GetRig().Rig.IsValid() && FNativeHost::NodeOf(*Fixture.Native()).IsBound()
		&& FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses == 1u);
	// The visit that takes the first use launches the unload of the fetched window behind the rig, taken by a later walk.
	TestTrue(TEXT("and its visit launches the unload behind the rig, not taken yet"),
		Residency->HasTaskInFlight() && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnloads == 0u);
	Fixture.Tick();
	const FRL5RigInstance* Instance = Fixture.Native()->GetRigInstance();
	TestEqual(TEXT("the frame ends from the ask to the first evaluation: the launch's and the take's"), NumFrameEnds, 2);
	if (!TestNotNull(TEXT("the update behind that frame's end evaluates the node and makes the instance"), Instance))
	{
		return false;
	}
	TestTrue(TEXT("the instance's lane 0 evaluates the asked LOD's rig LOD"), Instance->GetLibraryInstance().lod(0u) == 0u);
	TestEqual(TEXT("one first use, taken at the frame end"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses, 1u);
	TestEqual(TEXT("no task waited for on the game thread"), FRL5SharedRigsTestSeam::GetNumTaskWaitsOnTheGameThread(*Residency), 0u);
	TestEqual(TEXT("no mapping made on the game thread"), FRL5SharedRigsTestSeam::GetNumMappingsCreatedOnTheGameThread(Residency->GetRig().Rig->GetRigLogic()), 0u);
	return true;
}

// The same ask with the first use's launch held across one more update: that update binds at its CacheBones' rebind,
// passes the source pose through and takes nothing; the launch released and its task waited for, the next update is
// steady and takes nothing, the frame's end behind it takes the first use and asks the node's rebind, and the update
// behind that binds the node and evaluates the rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAHeldFirstUseBindsAtTheUpdateBehindItsEnd,
	"RigLogic5.RL5.AnimNode.AStreamedFirstUseHeldPastAnUpdateBindsAtTheUpdateBehindTheFrameEndThatTakesIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAHeldFirstUseBindsAtTheUpdateBehindItsEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held);
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset;
	Fixture.Mesh->AddAssetUserData(UserData);

	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	// The ask: the first update's bind.
	Fixture.Tick();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the ask makes the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	// The seam holds the launch at its issue: no read is issued until the hold is released.
	UE::Tasks::FTaskEvent Hold(UE_SOURCE_LOCATION);
	FRL5SharedRigsTestSeam::HoldTheNextLaunch(*Residency, Hold);
	FRL5SharedRigsTestSeam::Advance(*Rigs, FApp::GetCurrentTime());
	Fixture.Tick();
	TestTrue(TEXT("the update with the launch held passes the source pose through and takes nothing"),
		Fixture.Native()->GetRigInstance() == nullptr && Residency->HasTaskInFlight() && Held->NumFlushes == 0 && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses == 0u);
	Hold.Trigger();
	FRL5SharedRigsTestSeam::WaitForTheIssue(*Residency);
	TestTrue(TEXT("released, the launch issues the one fetch"), Held->NumFlushes == 1 && Held->NumHeld() > 0);
	// Every read answered on every path: a task behind a read left held is waited for by the next save's FinishAllCompilation.
	Held->Release([](int32) { return EStatus::Done; });
	if (!TestTrue(TEXT("its reads answered, the task ends on its worker"), WaitUntil([&Residency]() { return Residency->IsTaskComplete(); })))
	{
		return false;
	}
	Fixture.Tick();
	TestTrue(TEXT("the steady update behind the task's end takes nothing"),
		Fixture.Native()->GetRigInstance() == nullptr && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses == 0u);
	FRL5SharedRigsTestSeam::Advance(*Rigs, FApp::GetCurrentTime());
	Fixture.Tick();
	const FRL5RigInstance* Instance = Fixture.Native()->GetRigInstance();
	if (!TestNotNull(TEXT("the frame's end behind it takes the first use, and the update behind that binds the node"), Instance))
	{
		return false;
	}
	TestTrue(TEXT("its lane 0 evaluates the asked LOD's rig LOD"), Instance->GetLibraryInstance().lod(0u) == 0u);
	TestEqual(TEXT("one first use"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses, 1u);
	return true;
}

// The residency's unit layout gate over a streamed image, the image's reads held by the test. On an image
// with a unit the gate refuses the residency answers Pending while that unit's read is held; behind its landing a
// call has no rig, Resident, the rig's verdict Ok, one error line, and the asset hands out its image still. A fetch
// whose reads the source answers Cancelled leaves its units not resident, which is no refusal: the shared rigs answer
// no rig, Failed, the rig's verdict Ok, the image still handed out, one warning, and issue no fetch per call; a LOD
// reported over the retry delay brings the one fetch again; its reads answered Cancelled too, the same with no
// second line; a caller with no node that asks behind the retry delay brings it again, and the rig compiles behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAUnitNotResidentIsNoRefusal,
	"RigLogic5.DNA3.Asset.AUnitThatIsNotResidentIsNoRefusalOfTheImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAUnitNotResidentIsNoRefusal::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	constexpr uint32 NumLODs = 3u;
	const FAuthoredRig Rig = AuthorRig(*this, NumLODs);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	// The frame's end behind LOD 0 reported to Asset's residency, which issues its fetch and launches the task behind it: a call
	// waits for that task, so none is made while the source holds its reads.
	const auto IssueFetch = [Rigs](UDNA3Asset& Asset, double NowSeconds)
	{
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(Asset);
		Residency->KeepAlive(FRL5MeshLOD{0});
		FRL5SharedRigsTestSeam::Advance(*Rigs, NowSeconds);
		return Residency;
	};
	{
		const int32 BreakingWord = FindBreakingWordPastTheInlineData(Bytes);
		if (!TestTrue(TEXT("a word of a unit past the inline data breaks the unit layout"), BreakingWord != INDEX_NONE))
		{
			return false;
		}
		TArray<uint8> Broken(Bytes);
		FMemory::Memset(Broken.GetData() + BreakingWord, 0xFF, 8);
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = MakeHeldAsset(Rig.Image.ToSharedRef(), Broken, Held);
		if (!TestNotNull(TEXT("an asset hands out the broken image streamed: its inline data is whole"), Asset))
		{
			return false;
		}
		const TSharedPtr<FDNA3Image> Image = Asset->GetImage();
		AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the DNA3 asset's image fails the unit layout gate behind its fetch"), EAutomationExpectedErrorFlags::Contains, 1);
		const TSharedPtr<FRL5Residency> Residency = IssueFetch(*Asset, FPlatformTime::Seconds());
		TestTrue(TEXT("a unit the gate refuses, its read held: no rig, Pending, the image still handed out"),
			!Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending && Held->NumHeld() > 0 && Asset->GetImage() == Image);
		Held->Release([](int32) { return EStatus::Done; });
		TestTrue(TEXT("once it has landed a call has no rig, Resident, the rig's verdict Ok, and the asset hands out its image still"),
			!FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result) && Asset->GetImage() == Image);
		Asset->MarkAsGarbage();
	}
	{
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held);
		if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
		{
			return false;
		}
		IConsoleVariable* RetryDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyRetryDelay"));
		if (!TestNotNull(TEXT("the console variable a.RigLogic5.ResidencyRetryDelay"), RetryDelay))
		{
			return false;
		}
		const float StatedRetryDelay = RetryDelay->GetFloat();
		AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the DNA3 asset's image did not arrive: the fetch of its units was cancelled"), EAutomationExpectedErrorFlags::Contains, 1);
		const TSharedPtr<FRL5Residency> Residency = IssueFetch(*Asset, FPlatformTime::Seconds());
		TestTrue(TEXT("the frame's end behind a LOD reported starts the one fetch"), !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending && Held->NumFlushes == 1 && Held->NumHeld() > 0);
		Held->Release([](int32) { return EStatus::Cancelled; });
		const TSharedPtr<FDNA3Image> Image = Asset->GetImage();
		TestTrue(TEXT("its reads answered Cancelled, its units not resident: no rig, Failed and no refusal, the rig's verdict Ok, the image still handed out"),
			!FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Failed && static_cast<bool>(Residency->GetRig().Result) && Asset->GetImage() == Image);
		TestTrue(TEXT("asked again, the same: no fetch is issued per call"),
			!FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Failed && Held->NumFlushes == 1 && Held->NumHeld() == 0);
		// One frame's end: the ones behind it would wait for the task behind the held reads.
		IssueFetch(*Asset, FPlatformTime::Seconds() + RetryDelay->GetFloat());
		TestTrue(TEXT("a LOD reported over the retry delay brings the one fetch again"), Held->NumFlushes == 2 && Held->NumHeld() > 0);
		Held->Release([](int32) { return EStatus::Cancelled; });
		TestTrue(TEXT("its reads answered Cancelled behind that fetch too: the same, with no second line"),
			!FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Failed && Held->NumFlushes == 2);
		// The units made resident ahead of the call, which waits for the task behind its fetch: a read held would hold it.
		bool bResident = false;
		{
			FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image->TryLockToFetch();
			const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
			Locked.ExpectFetch(Fetched).Fetch(nullptr, Fetched);
			Held->Release([](int32) { return EStatus::Done; });
			bResident = Fetched.IsCompleted() && Locked.Commit() == EStatus::Done;
		}
		const int32 NumFlushesAhead = Held->NumFlushes;
		// The take reads FPlatformTime for the retry delay: the delay a millisecond, and the clock waited on until it reads
		// ten of them past BehindTheMiss, which the take above took its miss no later than. The millisecond is set by code
		// and that setting taken away again.
		const double BehindTheMiss = FPlatformTime::Seconds();
		const EConsoleVariableFlags StatedSetBy = static_cast<EConsoleVariableFlags>(RetryDelay->GetFlags() & ECVF_SetByMask);
		RetryDelay->Set(0.001f, ECVF_SetByCode);
		const bool bWaited = WaitUntil([BehindTheMiss]() { return FPlatformTime::Seconds() > BehindTheMiss + 0.01; });
		const bool bCompiled = bWaited && bResident && FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result);
		const bool bFetchedAgain = bWaited && bResident && Held->NumFlushes == NumFlushesAhead + 1 && Held->NumHeld() == 0;
		RetryDelay->Unset(ECVF_SetByCode);
		TestTrue(TEXT("a caller with no node that asks behind the retry delay brings the one fetch again"), bFetchedAgain);
		const EConsoleVariableFlags SetBy = static_cast<EConsoleVariableFlags>(RetryDelay->GetFlags() & ECVF_SetByMask);
		TestTrue(TEXT("the retry delay has the value it had, set by who had set it"), RetryDelay->GetFloat() == StatedRetryDelay && SetBy == StatedSetBy);
		AddInfo(FString::Printf(TEXT("a.RigLogic5.ResidencyRetryDelay is %g, set by %s"), RetryDelay->GetFloat(), GetConsoleVariableSetByName(SetBy)));
		TestTrue(TEXT("and behind it the rig compiles"), bCompiled);
		Asset->MarkAsGarbage();
	}
	return true;
}

// An asset destroyed holding its streamed image alone with a fetch in flight whose locked image ended asks the reads to
// end and is not ready to finish until they land, so its image never ends with a read in flight and its end blocks on
// none. The image's reads held by the test: not ready until the test lands them, then ready, and one full purge
// collects the asset and ends the image, which answers the landed reads ahead of its source's end. An asset loaded from
// its package and collected with a fetch in flight: one full purge collects it, and when it returns the fetch has
// landed or been cancelled and the image has ended.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetEndsWithAFetchInFlight,
	"RigLogic5.DNA3.Asset.AnAssetDestroyedWithAFetchInFlightIsNotReadyToFinishUntilItsReadsLand",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetEndsWithAFetchInFlight::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	if (Bytes.IsEmpty() || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
	{
		return false;
	}
	{
		const TSharedPtr<FDNA3Image> Whole = ImportImage(*this, TArray<uint8>(Bytes));
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = Whole.IsValid() ? MakeHeldAsset(Whole.ToSharedRef(), Bytes, Held) : nullptr;
		if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
		{
			return false;
		}
		// The asset's reference to its image is the only one: the held source stands while the image does.
		const TWeakPtr<const FDNA3Image> Image = Asset->GetImage();
		const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
		const TWeakObjectPtr<UDNA3Asset> Collected(Asset);
		// Its fetch lock ends at once: the fetch is the image's.
		const UE::Tasks::FTaskEvent OfAnother(UE_SOURCE_LOCATION);
		Asset->GetImage()->TryLockToFetch().ExpectFetch(OfAnother).Fetch(nullptr, OfAnother);
		if (!TestTrue(TEXT("the fetch is in flight, its reads held"), !OfAnother.IsCompleted() && Held->NumHeld() > 0))
		{
			Held->Release([](int32) { return n2io::ReadResult::Status::Cancelled; });
			return false;
		}
		// Its end step by step, as a collection takes it: BeginDestroy asks the reads to end - the held source ends none,
		// as a storage that cannot stop a read in flight - and the asset is not ready to finish, its image standing,
		// until the reads land.
		Held->bCancelEndsNoRead = true;
		// The test takes the collector's first step itself: a collection's purge would wait on the reads the test holds.
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		Asset->ConditionalBeginDestroy();
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
		const bool bHeldBack = Held->NumCancels == 1 && !Asset->IsReadyForFinishDestroy() && Image.IsValid() && !OfAnother.IsCompleted();
		Held->Release([](int32) { return n2io::ReadResult::Status::Cancelled; });
		TestTrue(TEXT("begun to be destroyed with its fetch in flight, the asset is not ready to finish until the reads land, then is"),
			bHeldBack && OfAnother.IsCompleted() && Asset->IsReadyForFinishDestroy());
		Asset->MarkAsGarbage();
		Asset = nullptr;
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		TestTrue(TEXT("one full purge then collects it and ends the image, which answers the landed reads ahead of its source's end"),
			!Collected.IsValid(true) && !Image.IsValid() && End->Num == 1 && End->NumUnanswered == 0);
	}
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("EndsInFlight"), Bytes))
	{
		return false;
	}
	TWeakPtr<const FDNA3Image> Image;
	const UE::Tasks::FTaskEvent OfAnother(UE_SOURCE_LOCATION);
	{
		const TSharedPtr<FDNA3Image> Streamed = Stored.Asset->GetImage();
		if (!TestTrue(TEXT("the asset hands out a streamed image"), Streamed.IsValid() && Streamed->IsStreamed()))
		{
			return false;
		}
		Image = Streamed;
		Streamed->TryLockToFetch().ExpectFetch(OfAnother).Fetch(nullptr, OfAnother);
	}
	// The package stays for the fixture, which resets its loader.
	UPackage* Package = Stored.Asset->GetPackage();
	Package->AddToRoot();
	const TWeakObjectPtr<UDNA3Asset> Collected(Stored.Asset);
	Stored.Asset->ClearFlags(RF_Public | RF_Standalone);
	Stored.Asset->MarkAsGarbage();
	Stored.Asset = nullptr;
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	Package->RemoveFromRoot();
	TestTrue(TEXT("collected with a fetch in flight by one full purge: the asset's image has ended, its fetch landed or cancelled"),
		!Collected.IsValid(true) && !Image.IsValid() && OfAnother.IsCompleted());
	return true;
}

// A residency whose asset has taken another image is released where the asset's residency is next asked,
// and that call waits for no task: with its task in flight the residency pending release stands, and its task
// is complete once it has ended, nothing having taken what it made. The frame's end behind
// the task ends the residency with no move of it: its destructor takes what the task made, its image ends
// on the game thread, and no line is logged for the image the asset no longer hands out.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigAResidencyPendingReleaseEndsAtAFramesEnd,
	"RigLogic5.RL5.SharedRig.AResidencyPendingReleaseEndsBehindItsTaskAndLogsNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigAResidencyPendingReleaseEndsAtAFramesEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		return false;
	}
	const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
	const double Now = FPlatformTime::Seconds();
	const FLoggedLines OfTheAsset(*Asset->GetPathName());
	TWeakPtr<FRL5Residency> PendingRelease;
	bool bReading = false;
	{
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
		PendingRelease = Residency;
		Residency->KeepAlive(FRL5MeshLOD{0});
		// Issues the fetch and launches the task behind it, which the release's landing runs.
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
		Held->Release([](int32) { return EStatus::Done; });
		Held = nullptr;
		bReading = Residency.IsValid() && Residency->HasTaskInFlight();
	}
	FDNA3AssetTestSeam::HandOut(*Asset, Rig.Image.ToSharedRef());
	const TSharedPtr<FRL5Residency> OfTheNextImage = Rigs->GetResidency(*Asset);
	bool bStands = false;
	bool bComplete = false;
	if (const TSharedPtr<FRL5Residency> Standing = PendingRelease.Pin())
	{
		bStands = Standing != OfTheNextImage && Standing->HasTaskInFlight();
		Standing->WaitForTask();
		bComplete = Standing->IsTaskComplete() && Standing->HasTaskInFlight() && !Standing->GetRig().Rig.IsValid();
	}
	TestTrue(TEXT("the asset hands out another image: its residency is another, and the one pending release stands with its task in flight"),
		bReading && OfTheNextImage.IsValid() && bStands && End->Num == 0);
	TestTrue(TEXT("once the task has ended it is complete, in flight still, and nothing has taken what it made"), bComplete);
	TestTrue(TEXT("the residency of the image now handed out has launched no task: none is in flight, none complete"),
		OfTheNextImage.IsValid() && !OfTheNextImage->HasTaskInFlight() && !OfTheNextImage->IsTaskComplete());
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the frame's end behind the task ends the residency pending release, and its image on the game thread"),
		!PendingRelease.IsValid() && End->Num == 1 && End->bOnTheGameThread);
	TestTrue(TEXT("and no line is logged for the image the asset no longer hands out"), OfTheAsset.Lines.IsEmpty());
	return true;
}

// A residency pending release whose task runs. A frame's end that finds the task of a residency pending release running
// - its fetch's reads held, so it cannot end there - leaves the residency standing, its task in flight with the image's
// one locked image in it; the first frame's end behind the task ends it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigAResidencyPendingReleaseWhoseTaskRuns,
	"RigLogic5.RL5.SharedRig.AResidencyPendingReleaseWhoseTaskRunsStandsUntilItEnds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigAResidencyPendingReleaseWhoseTaskRuns::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const double Now = FPlatformTime::Seconds();
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		return false;
	}
	TWeakPtr<FRL5Residency> PendingRelease;
	{
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
		PendingRelease = Residency;
		Residency->KeepAlive(FRL5MeshLOD{0});
		// Issues the fetch and launches the task behind it, which runs once the held reads land.
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	}
	FDNA3AssetTestSeam::HandOut(*Asset, Rig.Image.ToSharedRef());
	Rigs->GetResidency(*Asset);
	// The frame's end the task is running at, its reads held.
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	{
		const TSharedPtr<FRL5Residency> Standing = PendingRelease.Pin();
		if (!TestTrue(TEXT("a frame's end found the task of a residency pending release running: it leaves the residency standing, its task in flight"), Standing.IsValid() && Standing->HasTaskInFlight() && !Standing->IsTaskComplete()))
		{
			if (Standing.IsValid())
			{
				Held->Release([](int32) { return EStatus::Done; });
				Standing->WaitForTask();
			}
			return false;
		}
		TestTrue(TEXT("and its image answers no locked image while its task reads"), !Standing->GetImage()->TryLock().IsValid());
		// The standing residency holds its image, which owns the held source.
		Held->Release([](int32) { return EStatus::Done; });
		Standing->WaitForTask();
		TestTrue(TEXT("its task is complete once it has ended"), Standing->IsTaskComplete());
	}
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the first frame's end behind the task has ended the residency pending release"), !PendingRelease.IsValid());
	return true;
}

// The residencies' Advance is bound to the end of the engine frame from the subsystem's Initialize to
// its Deinitialize.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigsAreBoundToTheFramesEnd,
	"RigLogic5.RL5.SharedRig.TheSharedRigsAreBoundToTheEndOfTheEngineFrameWhileTheyLive",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigsAreBoundToTheFramesEnd::RunTest(const FString& Parameters)
{
	const URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	TestTrue(TEXT("the engine's shared rigs are bound to the end of the engine frame"), Rigs != nullptr && FCoreDelegates::OnEndFrame.IsBoundToObject(Rigs));
	const TStrongObjectPtr<URL5SharedRigs> Own(NewObject<URL5SharedRigs>(GetTransientPackage(), NAME_None, RF_Transient));
	FSubsystemCollection<UEngineSubsystem> Collection;
	Own->Initialize(Collection);
	TestTrue(TEXT("shared rigs that are initialized are bound"), FCoreDelegates::OnEndFrame.IsBoundToObject(Own.Get()));
	Own->Deinitialize();
	TestFalse(TEXT("deinitialized, they are not"), FCoreDelegates::OnEndFrame.IsBoundToObject(Own.Get()));
	return true;
}

// The end of an engine frame is the residencies' Advance: the test reports LOD 0 of a streamed image at each frame, as
// a node's Bind does, its reads held, and advances nothing - the engine's own frames issue the one fetch and launch the
// task behind the reads the test answers, and the first frame's end or report behind the task's end takes its rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigsAdvanceAtTheFramesEnd,
	"RigLogic5.RL5.SharedRig.TheEndOfAnEngineFrameAdvancesTheResidencies",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigsAdvanceAtTheFramesEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	// What stands across the frames. A latent command the framework drops leaves no read held: a
	// collection waits for the answers of an asset's held reads.
	struct FFrames
	{
		~FFrames()
		{
			if (Held != nullptr && Held->NumHeld() > 0)
			{
				Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
			}
		}

		TStrongObjectPtr<UDNA3Asset> Asset;
		TSharedPtr<FRL5Residency> Residency;
		FHeldByteSource* Held = nullptr;
		double Deadline = 0.0;
	};

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const TSharedRef<FFrames> Frames = MakeShared<FFrames>();
	Frames->Asset.Reset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Frames->Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Frames->Asset.IsValid()))
	{
		return false;
	}
	Frames->Residency = Rigs->GetResidency(*Frames->Asset);
	Frames->Residency->KeepAlive(FRL5MeshLOD{0});
	Frames->Deadline = FPlatformTime::Seconds() + 30.0;
	TestTrue(TEXT("a LOD reported issues nothing"), Frames->Held->NumFlushes == 0 && !Frames->Residency->GetRig().Rig.IsValid());
	AddCommand(new FFunctionLatentCommand([this, Frames]()
	{
		// No read stays held behind the test.
		if (Frames->Held->NumHeld() > 0)
		{
			Frames->Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		}
		const bool bStands = Frames->Residency->GetRig().Rig.IsValid();
		if (!bStands && FPlatformTime::Seconds() < Frames->Deadline)
		{
			Frames->Residency->KeepAlive(FRL5MeshLOD{0});
			return false;
		}
		TestTrue(TEXT("the engine's frames issue the one fetch for the LOD reported and launch its task, and its rig is taken"), bStands && Frames->Held->NumFlushes == 1);
		return true;
	}));
	return true;
}

// A layout the residency's task refuses, of an image the asset has replaced by then with no Bind and no
// Get in between. The frame's end that takes the refusal launches the task that unloads what the residency
// brought; the one behind it leaves the residency standing, its count the inline data's, and another's fetch of
// the image replaced behind it alone; the frame's end behind that fetch leaves it standing as it was, until the asset's next
// residency releases it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigARefusedLayoutOfAReplacedImage,
	"RigLogic5.RL5.SharedRig.ARefusedLayoutOfAnImageTheAssetHasReplacedStandsUntilTheAssetsNextResidency",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigARefusedLayoutOfAReplacedImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	TArray<uint8> Broken(Bytes);
	const int32 BreakingWord = FindBreakingWordPastTheInlineData(Broken);
	if (!TestTrue(TEXT("a word of a unit past the inline data breaks the unit layout"), BreakingWord != INDEX_NONE))
	{
		return false;
	}
	FMemory::Memset(Broken.GetData() + BreakingWord, 0xFF, 8);
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Broken, Held));
	FHeldByteSource* HeldNext = new FHeldByteSource(Bytes);
	const TSharedPtr<FDNA3Image> Next = FDNA3ImageTestSeam::Load(TConstArrayView<uint8>(Bytes).Left(ManifestLength(Bytes)), TUniquePtr<FDNA3ByteSource>(HeldNext)).Image;
	if (!TestTrue(TEXT("an asset hands out the broken image streamed, and another streamed image loads"), Asset.IsValid() && Next.IsValid()))
	{
		return false;
	}
	// Kept past its residency: the held source stands with it.
	const TSharedPtr<FDNA3Image> Image = Asset->GetImage();
	const TWeakPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	const double Now = FPlatformTime::Seconds();
	Residency.Pin()->KeepAlive(FRL5MeshLOD{0});
	// Issues the fetch and launches the task behind it, which the release's landing runs.
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the DNA3 asset's image fails the unit layout gate behind its fetch"), EAutomationExpectedErrorFlags::Contains, 1);
	Held->Release([](int32) { return EStatus::Done; });
	bool bReading = false;
	if (const TSharedPtr<FRL5Residency> Reading = Residency.Pin())
	{
		Reading->WaitForTask();
		bReading = Reading->HasTaskInFlight() && !Image->TryLock().IsValid();
	}
	FDNA3AssetTestSeam::HandOut(*Asset, Next.ToSharedRef());
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	// The take of the refusal launched the task that unloads what the residency brought, the locked image inside it; the frame's
	// end behind it takes it, and another's fetch brings the units again.
	bool bUnloadLaunched = false;
	if (const TSharedPtr<FRL5Residency> Unloading = Residency.Pin())
	{
		bUnloadLaunched = Unloading->HasTaskInFlight() && !Image->TryLock().IsValid();
		Unloading->WaitForTask();
	}
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	const bool bUnloaded = bReading && bUnloadLaunched && HoldsTheInlineUnitsAlone(Image->TryLock());
	const uint64 InlineDataSize = ResidentSizeOf(Image->TryLock());
	const UE::Tasks::FTaskEvent OfAnother(UE_SOURCE_LOCATION);
	Image->TryLockToFetch().ExpectFetch(OfAnother).Fetch(nullptr, OfAnother);
	bool bRefused = false;
	if (const TSharedPtr<FRL5Residency> Standing = Residency.Pin())
	{
		bRefused = !Standing->HasTaskInFlight() && !Standing->GetRig().Rig.IsValid() && Standing->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Standing->GetRig().Result)
			&& Standing->GetResidentSize() == InlineDataSize;
	}
	TestTrue(TEXT("the asset takes another image behind the task, which holds the image's one locked image: the frame's end that takes the refusal launches the task that unloads alone, and the one behind it leaves the residency standing, its count the inline data's, and another's fetch behind it alone"),
		bUnloaded && bRefused && !OfAnother.IsCompleted() && Held->NumHeld() > 0 && Asset->GetImage() == Next);
	Held->Release([](int32) { return EStatus::Done; });
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the frame's end behind that fetch's landing leaves the residency standing, its count the inline data's"),
		OfAnother.IsCompleted() && Residency.IsValid() && Residency.Pin()->GetResidentSize() == InlineDataSize && InlineDataSize > 0u && InlineDataSize < static_cast<uint64>(Bytes.Num()) && Asset->GetImage() == Next);
	const TSharedPtr<FRL5Residency> OfNext = Rigs->GetResidency(*Asset);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the asset's next residency is of the image it hands out, and the frame's end behind it ends the one pending release"),
		OfNext.IsValid() && &OfNext->GetImage().Get() == Next.Get() && !Residency.IsValid());
	return true;
}

// A residency released with its task's fetch in flight cancels nothing where it is released: every read stays
// held, and until they land and the task behind them ends a frame's end leaves the residency standing. Landed
// Cancelled, the task's commit keeps no unit the fetch asked for; the frame's end behind the task ends the residency,
// and its image on the game thread.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigAResidencyPendingReleaseWaitsForItsFetch,
	"RigLogic5.RL5.SharedRig.AResidencyPendingReleaseWithItsFetchInFlightCancelsNothingAndEndsBehindItsTask",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigAResidencyPendingReleaseWaitsForItsFetch::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		return false;
	}
	const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
	// Kept until its units are counted.
	TSharedPtr<const FDNA3Image> Image = Asset->GetImage();
	const uint64 InlineDataSize = ResidentSizeOf(Image->TryLock());
	const double Now = FPlatformTime::Seconds();
	const TWeakPtr<FRL5Residency> PendingRelease = Rigs->GetResidency(*Asset);
	PendingRelease.Pin()->KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	const int32 NumHeld = Held->NumHeld();
	const bool bFetching = Image->HasFetchInFlight() && NumHeld > 0 && PendingRelease.IsValid() && PendingRelease.Pin()->HasTaskInFlight();
	FDNA3AssetTestSeam::HandOut(*Asset, Rig.Image.ToSharedRef());
	const TSharedPtr<FRL5Residency> OfTheNextImage = Rigs->GetResidency(*Asset);
	TestTrue(TEXT("the asset hands out another image: the residency released cancels nothing, every read of its task's fetch held"),
		bFetching && OfTheNextImage.IsValid() && Held->NumHeld() == NumHeld && Image->HasFetchInFlight());
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("its reads not landed yet, a frame's end leaves the residency pending release standing"), PendingRelease.IsValid() && PendingRelease.Pin() != OfTheNextImage && End->Num == 0);
	Held->Release([](int32) { return n2io::ReadResult::Status::Cancelled; });
	bool bNoUnitKept = false;
	if (const TSharedPtr<FRL5Residency> Standing = PendingRelease.Pin())
	{
		FRL5Residency& Waited = *Standing;
		bNoUnitKept = WaitUntil([&Waited]() { return Waited.IsTaskComplete(); })
			&& ResidentSizeOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Waited)) == InlineDataSize;
	}
	TestTrue(TEXT("landed Cancelled, the reads run the task, whose commit keeps no unit"), !Image->HasFetchInFlight() && bNoUnitKept);
	Held = nullptr;
	Image.Reset();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the frame's end behind the task ends the residency pending release, and its image on the game thread"),
		!PendingRelease.IsValid() && End->Num == 1 && End->bOnTheGameThread);
	return true;
}

#if STATS
// The GetResidentSize of a residency pending release, the addend of the stat Resident Image Bytes, which no test
// reads: a frame's end takes it anew from the image as it stands. A residency pending release standing behind a
// holder of its rig, units fetched since it last counted, answers the bytes its image holds now. Behind
// a fetch whose reads have landed in part its image answers no locked image, and the count it last took stands.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigAResidencyPendingReleaseIsCountedAsItsImageStands,
	"RigLogic5.RL5.SharedRig.AResidencyPendingReleaseIsCountedAsItsImageStands",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigAResidencyPendingReleaseIsCountedAsItsImageStands::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const double Now = FPlatformTime::Seconds();

	{
		FHeldByteSource* Held = nullptr;
		const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
		if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
		{
			return false;
		}
		const TSharedPtr<FDNA3Image> Image = Asset->GetImage();
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
		TSharedPtr<FRL5SharedRig> HeldRig;
		{
			Residency->KeepAlive(FRL5MeshLOD{0});
			// Issues the fetch and launches the task behind it, which the release's landing runs.
			FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
			Held->Release([](int32) { return EStatus::Done; });
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
			HeldRig = Residency->GetRig().Rig;
			// The take launched the task that unloads alone; the frame's end behind it takes it and counts.
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
		}
		const uint64 Counted = Residency->GetResidentSize();
		bool bCounted = false;
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Behind = Image->TryLock();
			bCounted = Counted > 0 && Counted == ResidentSizeOf(Behind) && HoldsTheInlineUnitsAlone(Behind);
		}
		if (!TestTrue(TEXT("behind its fetch and its task the residency holds its rig and has counted what the task's unload left: the inline data"),
			HeldRig.IsValid() && bCounted))
		{
			return false;
		}
		FDNA3AssetTestSeam::HandOut(*Asset, Rig.Image.ToSharedRef());
		const TSharedPtr<FRL5Residency> OfTheNextImage = Rigs->GetResidency(*Asset);
		const UE::Tasks::FTaskEvent OfEveryUnit(UE_SOURCE_LOCATION);
		Image->TryLockToFetch().ExpectFetch(OfEveryUnit).Fetch(nullptr, OfEveryUnit);
		Held->Release([](int32) { return EStatus::Done; });
		// The next fetch lock answers the landed reads.
		const uint64 Fetched = ResidentSizeOf(Image->TryLockToFetch());
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
		TestTrue(TEXT("pending release, its rig held, units fetched behind its last count: the frame's end counts the bytes its image holds now"),
			OfTheNextImage.IsValid() && OfTheNextImage != Residency && OfEveryUnit.IsCompleted() && Fetched > Counted && Residency->GetResidentSize() == Fetched);
	}

	{
		FHeldByteSource* Held = nullptr;
		const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
		if (!TestTrue(TEXT("a second asset hands out the image streamed from a held source"), Asset.IsValid()))
		{
			return false;
		}
		const TSharedPtr<const FDNA3Image> Image = Asset->GetImage();
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
		Residency->KeepAlive(FRL5MeshLOD{0});
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
		const bool bFetching = Image->HasFetchInFlight() && Held->NumHeld() > 1 && Residency->HasTaskInFlight();
		const uint64 Before = Residency->GetResidentSize();
		Held->Release([](int32) { return EStatus::Done; }, 1);
		const bool bNoLockedImage = Image->HasFetchInFlight() && !Image->TryLock().IsValid();
		FDNA3AssetTestSeam::HandOut(*Asset, Rig.Image.ToSharedRef());
		const TSharedPtr<FRL5Residency> OfTheNextImage = Rigs->GetResidency(*Asset);
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
		TestTrue(TEXT("pending release behind a fetch one of whose reads has landed, the others in flight: its image answers no locked image, and the frame's end leaves the count it last took"),
			bFetching && bNoLockedImage && OfTheNextImage.IsValid() && OfTheNextImage != Residency && Image->HasFetchInFlight() && Residency->GetResidentSize() == Before);
		// No read stays held behind the test: the residency pending release ends behind its task.
		Held->Release([](int32) { return EStatus::Cancelled; });
	}
	return true;
}
#endif

// A residency whose asset is collected is released by the collection, not ended in it, and stands
// while anything holds its rig: the frame's end behind the last holder ends it, and its image on the
// game thread.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigAResidencyOutlivesItsCollectedAsset,
	"RigLogic5.RL5.SharedRig.AResidencyWhoseAssetIsCollectedStandsWhileItsRigIsHeld",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigAResidencyOutlivesItsCollectedAsset::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held);
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
	const double Now = FPlatformTime::Seconds();
	const TWeakPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	TSharedPtr<FRL5SharedRig> HeldRig;
	{
		Residency.Pin()->KeepAlive(FRL5MeshLOD{0});
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
		Held->Release([](int32) { return EStatus::Done; });
		Held = nullptr;
		EndFrames(*Asset, Now);
		if (const TSharedPtr<FRL5Residency> Standing = Residency.Pin())
		{
			HeldRig = Standing->GetRig().Rig;
		}
	}
	Asset->MarkAsGarbage();
	Asset = nullptr;
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	TestTrue(TEXT("its rig held and its asset collected, the residency stands, and its image with it"), HeldRig.IsValid() && Residency.IsValid() && End->Num == 0);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("a frame's end with the rig held leaves it standing"), Residency.IsValid() && End->Num == 0);
	HeldRig.Reset();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the frame's end behind the rig's last holder ends it, and its image on the game thread"),
		!Residency.IsValid() && End->Num == 1 && End->bOnTheGameThread);
	return true;
}

// A fetch whose read the source holds stays in flight until the source lands it. Its locked image held - a residency's
// task's, as in a game -, a destroyed asset asks no cancel and is not ready to finish until the read lands; behind the
// landing, answered Cancelled, the fetch commits Cancelled, one full purge collects the asset, and the image ends with the
// locked image. Its locked image ended, the image is the asset's alone: one full purge collects the asset at once, its
// BeginDestroy's cancel landing the held read, and ends the image, which answers the read ahead of its source's end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigACollectionCancelsOrWaitsForAHeldRead,
	"RigLogic5.RL5.SharedRig.ACollectionCancelsAHeldReadOrWaitsForTheLockedImageHoldingIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigACollectionCancelsOrWaitsForAHeldRead::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	for (const bool bLockedImageHeld : {true, false})
	{
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held);
		if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
		{
			return false;
		}
		const TWeakObjectPtr<UDNA3Asset> Collected(Asset);
		const TWeakPtr<const FDNA3Image> Image = Asset->GetImage();
		const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Asset->GetImage()->TryLockToFetch();
		const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
		Locked.ExpectFetch(Fetched).Fetch(nullptr, Fetched);
		if (!bLockedImageHeld)
		{
			Locked = FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
		}
		if (!TestTrue(TEXT("the fetch is in flight, its read held"), !Fetched.IsCompleted() && Held->NumHeld() > 0))
		{
			Locked = FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
			Held->Release([](int32) { return n2io::ReadResult::Status::Cancelled; });
			return false;
		}
		if (bLockedImageHeld)
		{
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			Asset->ConditionalBeginDestroy();
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
			const bool bWaits = Held->NumCancels == 0 && !Asset->IsReadyForFinishDestroy() && !Fetched.IsCompleted() && Held->NumHeld() > 0;
			Held->Release([](int32) { return n2io::ReadResult::Status::Cancelled; });
			const bool bCancelled = Fetched.IsCompleted() && Locked.Commit() == n2io::ReadResult::Status::Cancelled;
			TestTrue(TEXT("its locked image held, a destroyed asset asks no cancel and is not ready to finish until the read lands; behind the source's answer the fetch commits Cancelled and the asset is ready"),
				bWaits && bCancelled && Asset->IsReadyForFinishDestroy());
		}
		Asset->MarkAsGarbage();
		Asset = nullptr;
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		if (bLockedImageHeld)
		{
			TestTrue(TEXT("one full purge then collects the asset, the image standing behind the locked image"), !Collected.IsValid(true) && Image.IsValid() && End->Num == 0);
			Locked = FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
			TestTrue(TEXT("the image ends with the locked image, every read answered"), !Image.IsValid() && End->Num == 1 && End->NumUnanswered == 0);
		}
		else
		{
			TestTrue(TEXT("its locked image ended, a full purge collects the asset at once, its cancel landing the held read, and ends its image, which answers the read ahead of its source's end"),
				!Collected.IsValid(true) && !Image.IsValid() && Fetched.IsCompleted() && End->Num == 1 && End->NumUnanswered == 0);
		}
	}
	return true;
}

// Shared rigs that are deinitialized end the residencies pending release as they stand: one whose rig
// is held still ends there, and its image on the game thread.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigsEndTheirResidenciesPendingRelease,
	"RigLogic5.RL5.SharedRig.SharedRigsThatAreDeinitializedEndTheResidenciesPendingRelease",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigsEndTheirResidenciesPendingRelease::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TStrongObjectPtr<URL5SharedRigs> Own(NewObject<URL5SharedRigs>(GetTransientPackage(), NAME_None, RF_Transient));
	FSubsystemCollection<UEngineSubsystem> Collection;
	Own->Initialize(Collection);
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		Own->Deinitialize();
		return false;
	}
	const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
	const double Now = FPlatformTime::Seconds();
	const TWeakPtr<FRL5Residency> Residency = Own->GetResidency(*Asset);
	TSharedPtr<FRL5SharedRig> HeldRig;
	{
		Residency.Pin()->KeepAlive(FRL5MeshLOD{0});
		// Issues the fetch and launches the task behind it, which the release's landing runs.
		FRL5SharedRigsTestSeam::Advance(*Own, Now);
		Held->Release([](int32) { return EStatus::Done; });
		Held = nullptr;
		if (const TSharedPtr<FRL5Residency> Reading = Residency.Pin())
		{
			Reading->WaitForTask();
			FRL5SharedRigsTestSeam::Advance(*Own, Now);
			HeldRig = Reading->GetRig().Rig;
		}
	}
	FDNA3AssetTestSeam::HandOut(*Asset, Rig.Image.ToSharedRef());
	const TSharedPtr<FRL5Residency> OfTheNextImage = Own->GetResidency(*Asset);
	FRL5SharedRigsTestSeam::Advance(*Own, Now);
	const bool bStands = HeldRig.IsValid() && OfTheNextImage.IsValid() && Residency.IsValid() && End->Num == 0;
	Own->Deinitialize();
	TestTrue(TEXT("a residency pending release whose rig is held stands at a frame's end, and ends where its shared rigs are deinitialized, its image on the game thread"),
		bStands && !Residency.IsValid() && End->Num == 1 && End->bOnTheGameThread);
	return true;
}

// Shared rigs deinitialized at exit with a residency's task in flight, its reads held, wait on the game thread for the
// reads another thread answers Failed half a second on (the engine failing reads at its shutdown) and return: the
// residency ends, and its image hands out a locked image again holding its inline units alone. No image ends with a fetch
// in flight: its Error line would fail the test.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigsDeinitializedWithATaskInFlightWaitForItsReads,
	"RigLogic5.RL5.SharedRig.SharedRigsDeinitializedWithATaskInFlightReturnBehindItsReadsFailedAndEndTheResidency",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigsDeinitializedWithATaskInFlightWaitForItsReads::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TStrongObjectPtr<URL5SharedRigs> Own(NewObject<URL5SharedRigs>(GetTransientPackage(), NAME_None, RF_Transient));
	FSubsystemCollection<UEngineSubsystem> Collection;
	Own->Initialize(Collection);
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		Own->Deinitialize();
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = Asset->GetImage();
	const TWeakPtr<FRL5Residency> Residency = Own->GetResidency(*Asset);
	bool bInFlight = false;
	if (const TSharedPtr<FRL5Residency> ReportedTo = Residency.Pin())
	{
		ReportedTo->KeepAlive(FRL5MeshLOD{0});
		FRL5SharedRigsTestSeam::Advance(*Own, FPlatformTime::Seconds());
		bInFlight = ReportedTo->HasTaskInFlight() && !ReportedTo->IsTaskComplete() && Held->NumHeld() > 0 && Held->NumFlushes == 1;
	}
	if (!TestTrue(TEXT("the frame's end behind the LOD reported issues the fetch and launches the task, its reads held"), bInFlight && Image.IsValid()))
	{
		Held->Release([](int32) { return EStatus::Done; });
		Own->Deinitialize();
		return false;
	}
	const TFuture<void> Lander = Async(EAsyncExecution::Thread, [Held]()
	{
		FPlatformProcess::Sleep(0.5f);
		Held->Release([](int32) { return EStatus::Failed; });
	});
	Own->Deinitialize();
	Lander.Wait();
	TestTrue(TEXT("the deinitialize returns behind the reads answered Failed, the residency ended, its image locked again holding its inline units alone, no read held"),
		!Residency.IsValid() && Held->NumHeld() == 0 && Held->NumFlushes == 1 && HoldsTheInlineUnitsAlone(Image->TryLock()));
	return true;
}

// A layout the residency's task refuses stands for the residency's life, the image handed out still; the
// units are unloaded as behind a rig, by the task the refusal's take launches, which holds the image's one locked image,
// so no fetch of another's is in flight on it. The take of that task finds them unloaded; another's fetch issued
// behind it is that fetch's: the frame's end behind it unloads nothing of it, with no second line.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigARefusalsUnitsAreUnloadedByTheTaskItsTakeLaunches,
	"RigLogic5.RL5.SharedRig.ARefusedLayoutsUnitsAreUnloadedByTheTaskItsTakeLaunchesAndAnothersFetchBehindItIsLeftAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigARefusalsUnitsAreUnloadedByTheTaskItsTakeLaunches::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	TArray<uint8> Broken(Rig.Image->GetBytes());
	const int32 BreakingWord = FindBreakingWordPastTheInlineData(Broken);
	if (!TestTrue(TEXT("a word of a unit past the inline data breaks the unit layout"), BreakingWord != INDEX_NONE))
	{
		return false;
	}
	FMemory::Memset(Broken.GetData() + BreakingWord, 0xFF, 8);
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Broken, Held));
	if (!TestTrue(TEXT("an asset hands out the broken image streamed: its inline data is whole"), Asset.IsValid()))
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = Asset->GetImage();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	const double Now = FPlatformTime::Seconds();
	Residency->KeepAlive(FRL5MeshLOD{0});
	// Issues the fetch and launches the task behind it, which the release's landing runs.
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the DNA3 asset's image fails the unit layout gate behind its fetch"), EAutomationExpectedErrorFlags::Contains, 1);
	Held->Release([](int32) { return EStatus::Done; });
	Residency->WaitForTask();
	const bool bReading = Residency->HasTaskInFlight() && !Image->TryLock().IsValid();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	const bool bUnloadLaunched = Residency->HasTaskInFlight() && !Image->TryLock().IsValid();
	Residency->WaitForTask();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	bool bUnloaded = false;
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Behind = Image->TryLock();
		bUnloaded = bReading && bUnloadLaunched && !Residency->HasTaskInFlight() && HoldsTheInlineUnitsAlone(Behind) && Residency->GetResidentSize() == ResidentSizeOf(Behind);
	}
	const UE::Tasks::FTaskEvent OfAnother(UE_SOURCE_LOCATION);
	Image->TryLockToFetch().ExpectFetch(OfAnother).Fetch(nullptr, OfAnother);
	TestTrue(TEXT("the task's refusal taken and the task that unloads alone launched by that take, holding the locked image; the frame's end behind it finds the units past the inline data unloaded, and another's fetch of the image issued behind it and in flight: no rig, Resident, the rig's verdict Ok, the asset hands out the image and its residency stands"),
		bUnloaded && !OfAnother.IsCompleted() && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result)
		&& Asset->GetImage() == Image && Rigs->GetResidency(*Asset) == Residency);

	Held->Release([](int32) { return EStatus::Done; });
	// The next fetch lock answers the landed reads.
	const uint64 Fetched = ResidentSizeOf(Image->TryLockToFetch());
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	bool bKept = false;
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Behind = Image->TryLock();
		bKept = Behind.IsValid() && !HoldsTheInlineUnitsAlone(Behind) && ResidentSizeOf(Behind) == Fetched;
	}
	TestTrue(TEXT("the frame's end behind that fetch unloads nothing of it: the refusal stands for the residency's life, the asset hands out its image still, with no second line"),
		OfAnother.IsCompleted() && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result)
		&& Asset->GetImage() == Image && Rigs->GetResidency(*Asset) == Residency && bKept);
	return true;
}

// A rig that stands with its units unloaded is no miss, and a residency pending release follows no LOD reported. The
// frames' ends behind the unload, each behind LOD 0 reported, leave the rig, Resident, the residency the asset's, the
// resident bytes the inline data's, nothing fetched. The asset then hands out another image: the residency of the
// image replaced is released, makes no move however late the frame - its lapsed LOD lets nothing go - and stands
// while its rig is held; the first frame's end behind the holder's let-go ends it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigARigStandingEvictedIsNoMiss,
	"RigLogic5.RL5.SharedRig.ARigStandingEvictedIsNoMissAndAResidencyPendingReleaseFollowsNoLODReported",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigARigStandingEvictedIsNoMiss::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const double Now = FPlatformTime::Seconds();
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		return false;
	}
	const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
	TWeakPtr<FRL5Residency> Standing;
	TSharedPtr<FRL5SharedRig> Holder;
	{
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
		Residency->KeepAlive(FRL5MeshLOD{0});
		// One frame's end while the source holds the reads: EndFrames waits for the task behind them.
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
		Held->Release([](int32) { return EStatus::Done; });
		EndFrames(*Asset, Now);
		Standing = Residency;
		Holder = Residency->GetRig().Rig;
		const uint64 InlineSize = Residency->GetResidentSize();
		bool bStands = Holder.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock());
		bStands = bStands && InlineSize == ResidentSizeOf(Residency->GetImage()->TryLock());
		for (int32 Frame = 0; Frame < 3; ++Frame)
		{
			Residency->KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::Advance(*Rigs, Now + Frame);
			bStands &= Rigs->GetResidency(*Asset) == Residency && Residency->GetRig().Rig == Holder && Residency->GetRig().Fetch == ERL5ImageFetch::Resident
				&& Residency->GetResidentSize() == InlineSize && Held->NumFlushes == 1;
		}
		TestTrue(TEXT("a rig standing with its units unloaded is no miss: each frame's end leaves the rig, Resident, the asset's residency, the inline data's bytes, nothing fetched"), bStands);
		Held->Release([](int32) { return EStatus::Done; });
	}
	Held = nullptr;

	FDNA3AssetTestSeam::HandOut(*Asset, Rig.Image.ToSharedRef());
	const TSharedPtr<FRL5Residency> OfTheNextImage = Rigs->GetResidency(*Asset);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now + 1000.0);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now + 2000.0);
	TestTrue(TEXT("pending release, it stands while its rig is held, however late the frame: its lapsed LOD lets nothing go"),
		OfTheNextImage.IsValid() && Standing.IsValid() && Standing.Pin() != OfTheNextImage && End->Num == 0);
	const TWeakPtr<FRL5SharedRig> Made = Holder;
	Holder.Reset();
	TestTrue(TEXT("the holder's let-go ends no rig: the residency pending release holds it"), Made.IsValid());
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now + 2000.0);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the first frame's end behind it ends the residency pending release: its rig and its image"),
		!Standing.IsValid() && !Made.IsValid() && End->Num == 1);
	return true;
}

// The NumLODs tag is the largest LOD span over the asset's own fragments, not its first fragment's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetNumLODsIsTheLargestSpan,
	"RigLogic5.DNA3.Asset.ItsNumLODsTagIsTheLargestSpanOverItsOwnFragments",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetNumLODsIsTheLargestSpan::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const TSharedPtr<FDNA3Image> Image = ImportImage(*this, AuthorLODImageBytes(*this, 0u, 2u));
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage());
	if (!TestTrue(TEXT("an asset takes an image of one asset's two fragments, the first declaring no LOD count and storing no object, the second 1"), Image.IsValid() && Asset->Import(Image.ToSharedRef())))
	{
		return false;
	}
	TestEqual(TEXT("its NumLODs tag is the larger span"), RegistryTag(*Asset, TEXT("NumLODs")), FString(TEXT("1")));
	Asset->MarkAsGarbage();
	return true;
}

namespace UE::RL5Module::StreamedAssetTests
{
	// The bytes Asset keeps of its image's bulk data, counted: the inline data and every payload in memory.
	static int64 CountStoredBytesHeld(const UDNA3Asset& Asset)
	{
		const TSharedRef<const FDNA3ImageBulkData> BulkData = FDNA3AssetTestSeam::GetBulkData(Asset);
		int64 Held = BulkData->GetInlineData().Num();
		for (int32 Payload = 0; Payload < BulkData->GetNumPayloads(); ++Payload)
		{
			Held += BulkData->GetPayload(Payload).IsBulkDataLoaded() ? BulkData->GetPayload(Payload).GetBulkDataSize() : 0;
		}
		return Held;
	}

	// Stored, Bytes saved to a package as Name and loaded back, the last 16 bytes of the payload that ends last
	// removed from the file with what follows them, the package's end tag kept: that payload runs past the file.
	// The engine loads the payloads a linker holds attached as it lets them go, behind the test, and says that
	// it reads past the file. False where Bytes are empty or the file holds no such payload.
	static bool StoreWithTheLastPayloadShort(FAutomationTestBase& Test, FStreamedAsset& Stored, const TCHAR* Name, TConstArrayView<uint8> Bytes)
	{
		Test.AddExpectedErrorPlain(TEXT("Requested read of"), EAutomationExpectedErrorFlags::Contains, 0);
		const auto TruncateTheEnd = [Bytes](TArray<uint8>& File)
		{
			const TArray<TArray<uint8>> Parts = StoredPartsOf(Bytes, [](TArrayView<uint8>) {});
			const TArray<int32> At = FindStoredParts(File, Parts);
			int32 End = INDEX_NONE;
			for (int32 Part = 0; Part + 1 < Parts.Num(); ++Part)
			{
				End = At[Part] != INDEX_NONE && Parts[Part].Num() >= 16 ? FMath::Max(End, At[Part] + Parts[Part].Num()) : End;
			}
			const int32 Tag = static_cast<int32>(sizeof(uint32));
			if (End == INDEX_NONE || End > File.Num() - Tag)
			{
				return false;
			}
			File.RemoveAt(End - 16, File.Num() - Tag - (End - 16));
			return true;
		};
		return !Bytes.IsEmpty() && Stored.Store(Test, Name, Bytes, TruncateTheEnd);
	}

	// Asset hands out the whole image of Bytes and keeps no byte of its image's bulk data: one image in memory.
	static bool HoldsOneWholeImage(const UDNA3Asset& Asset, TConstArrayView<uint8> Bytes)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset.GetImage();
		return Image.IsValid() && !Image->IsStreamed() && HoldSameBytes(Image->GetBytes(), Bytes) && CountStoredBytesHeld(Asset) == 0
			&& FDNA3AssetTestSeam::GetBulkData(Asset)->GetNumPayloads() == 0 && !FDNA3AssetTestSeam::GetSavedLayout(Asset).IsValid();
	}

	static bool SaveOver(UDNA3Asset& Asset, const FString& Filename)
	{
		FSavePackageArgs Arguments;
		Arguments.TopLevelFlags = RF_Public | RF_Standalone;
		return UPackage::SavePackage(Asset.GetPackage(), &Asset, *Filename, Arguments);
	}
}

// An editor holds one image: the stored pieces are read into the whole image and released behind a load, a
// duplicate and a rename, the bytes counted; and behind a save over the loaded file, which writes through the
// save's stored layout after Serialize, and behind a save that fails after it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAnEditorHoldsOneImage,
	"RigLogic5.DNA3.Asset.AnEditorHoldsOneImageBehindALoadADuplicateARenameAndASave",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAnEditorHoldsOneImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	FStreamedAsset Stored;
	if (Bytes.IsEmpty() || !Stored.Store(*this, TEXT("OneImage"), Bytes))
	{
		return false;
	}
	UDNA3Asset& Asset = *Stored.Asset;
	TestTrue(TEXT("behind the load"), HoldsOneWholeImage(Asset, Bytes));

	// A duplicate's archive is no transaction's: it carries the image whole.
	UDNA3Asset* Duplicate = DuplicateObject<UDNA3Asset>(&Asset, GetTransientPackage());
	TestTrue(TEXT("behind a duplicate, both"), Duplicate != nullptr && HoldsOneWholeImage(*Duplicate, Bytes) && HoldsOneWholeImage(Asset, Bytes));
	if (Duplicate != nullptr)
	{
		Duplicate->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional);
		TestTrue(TEXT("behind a rename"), HoldsOneWholeImage(*Duplicate, Bytes));
		Duplicate->MarkAsGarbage();
	}

	// Over the loaded file: the engine writes the payloads through the save's stored layout behind Serialize.
	TestTrue(TEXT("a save over the loaded file saves, its stored layout released behind the write"), SaveOver(Asset, Stored.GetFilename()) && HoldsOneWholeImage(Asset, Bytes));
	{
		TArray<uint8> Saved;
		TestTrue(TEXT("and the file it wrote holds the image's bytes"), FFileHelper::LoadFileToArray(Saved, *Stored.GetFilename()) && FindOnce(Saved, TConstArrayView<uint8>(Bytes).Left(64)) != INDEX_NONE);
	}

	// A save over a file a reader holds open writes the package to its temporary file, then fails to move
	// the held file aside; its linker still lets the stored layout go.
	const FString Held = FPaths::Combine(FPaths::GetPath(Stored.GetFilename()), TEXT("OneImageHeld.uasset"));
	const TArray<uint8> Placeholder({0u});
	if (!TestTrue(TEXT("a file to hold open is written"), FFileHelper::SaveArrayToFile(Placeholder, *Held)))
	{
		return false;
	}
	{
		const TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*Held));
		AddExpectedErrorPlain(TEXT("OneImageHeld"), EAutomationExpectedErrorFlags::Contains, 0);
		AddExpectedMessagePlain(TEXT("OneImageHeld"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
		TestTrue(TEXT("a failed save fails, its stored layout released"), Reader.IsValid() && !SaveOver(Asset, Held) && HoldsOneWholeImage(Asset, Bytes));
	}
	TestTrue(TEXT("the held file is removed"), IFileManager::Get().Delete(*Held, false, false, true));
	// The failed save leaves its temporary file in the project's Saved directory.
	TArray<FString> Left;
	IFileManager::Get().FindFiles(Left, *FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("OneImageHeld*.tmp")), true, false);
	for (const FString& Name : Left)
	{
		TestTrue(TEXT("the failed save's temporary file is removed"), IFileManager::Get().Delete(*FPaths::Combine(FPaths::ProjectSavedDir(), Name), false, false, true));
	}
	return true;
}

// A transaction records nothing of the image: the record its archive writes holds no image byte, and a restore from it
// reads none. The annotation the asset hands the transaction holds the image: an undo hands back the very image
// recorded and a redo the one that replaced it, nothing read again and no gate run.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetATransactionStoresNoImageBytes,
	"RigLogic5.DNA3.Asset.ATransactionStoresNoImageBytesAndItsUndoHandsOutTheSameImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetATransactionStoresNoImageBytes::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const TArray<uint8> OtherBytes = AuthorLODImageBytes(*this, 2u);
	const TSharedPtr<FDNA3Image> Image = Bytes.IsEmpty() ? nullptr : ImportImage(*this, TArray<uint8>(Bytes));
	const TSharedPtr<FDNA3Image> Other = OtherBytes.IsEmpty() ? nullptr : ImportImage(*this, TArray<uint8>(OtherBytes));
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("the asset takes the image"), Image.IsValid() && Other.IsValid() && Asset->Import(Image.ToSharedRef())))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	// As a transaction records an object ahead of its change: its annotation, then its state through a transacting archive.
	const TSharedPtr<ITransactionObjectAnnotation> Recorded = Asset->FindOrCreateTransactionAnnotation();
	TArray<uint8> Record;
	{
		FMemoryWriter Writer(Record, true);
		Writer.SetIsTransacting(true);
		FObjectAndNameAsStringProxyArchive Saving(Writer, false);
		Asset->Serialize(Saving);
	}
	TestTrue(TEXT("the record holds no byte of the image"), Record.Num() < Bytes.Num() && FindOnce(Record, TConstArrayView<uint8>(Bytes).Left(64)) == INDEX_NONE);
	const bool bReplaced = Asset->Import(Other.ToSharedRef()) && Asset->GetImage() == Other;
	// As an undo applies the record: the state it replaces recorded for the redo, the record read back through a
	// transacting archive, then PostEditUndo with the record's annotation.
	const TSharedPtr<ITransactionObjectAnnotation> ForTheRedo = Asset->FindOrCreateTransactionAnnotation();
	const auto Restore = [&Record](UDNA3Asset& Target)
	{
		FMemoryReader Reader(Record, true);
		Reader.SetIsTransacting(true);
		Reader.SetCustomVersions(FCurrentCustomVersions::GetAll());
		FObjectAndNameAsStringProxyArchive Loading(Reader, false);
		Target.Serialize(Loading);
	};
	Restore(*Asset);
	Asset->PostEditUndo(Recorded);
	TestTrue(TEXT("the undo hands out the very image recorded, whole, and keeps no stored byte"), bReplaced && Asset->GetImage() == Image && HoldsOneWholeImage(*Asset, Bytes));
	Asset->PostEditUndo(ForTheRedo);
	TestTrue(TEXT("the redo hands out the image that replaced it"), Asset->GetImage() == Other);
	UDNA3Asset* Restored = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	Restore(*Restored);
	TestFalse(TEXT("a restore from the record alone hands out no image: the record holds none"), Restored->GetImage().IsValid());
	Restored->MarkAsGarbage();
	Asset->MarkAsGarbage();
	return true;
}

// An editor's load of a package reads every payload of the image's stored layout not in memory through the batch
// request, the payloads attached to the package's linker among them: the image it hands out is its source byte for
// byte, it keeps no stored byte, and the linker is in no error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAnEditorLoadReadsThroughTheBatchRequest,
	"RigLogic5.DNA3.Asset.AnEditorLoadReadsEveryPayloadThroughTheBatchRequest",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAnEditorLoadReadsThroughTheBatchRequest::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	FStreamedAsset Stored;
	if (Bytes.IsEmpty() || !Stored.Store(*this, TEXT("ReadByTheBatch"), Bytes))
	{
		return false;
	}
	const FLinkerLoad* Linker = Stored.Asset->GetLinker();
	TestTrue(TEXT("the loaded asset hands out its source image whole, byte for byte, keeps no stored byte, and its linker is in no error"),
		HoldsOneWholeImage(*Stored.Asset, Bytes) && Linker != nullptr && !Linker->IsError());
	return true;
}

// A save of the asset's package waits for the reads of a fetch over an image the asset has replaced, which a residency
// pending release may still hold: the image before stands with its fetch in flight across an Import of another image,
// and the asset's PreSave returns behind that fetch's landing, which another thread gives half a second on.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetASaveWaitsForEveryFetch,
	"RigLogic5.DNA3.Asset.ASaveWaitsForEveryFetchOverItsBulkData",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetASaveWaitsForEveryFetch::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const TSharedPtr<FDNA3Image> Whole = Bytes.IsEmpty() ? nullptr : ImportImage(*this, TArray<uint8>(Bytes));
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = Whole.IsValid() ? MakeHeldAsset(Whole.ToSharedRef(), Bytes, Held) : nullptr;
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Before = Asset->GetImage();
	const UE::Tasks::FTaskEvent OfTheBefore(UE_SOURCE_LOCATION);
	Before->TryLockToFetch().ExpectFetch(OfTheBefore).Fetch(nullptr, OfTheBefore);
	const bool bInFlight = !OfTheBefore.IsCompleted() && Held->NumHeld() > 0;
	const bool bReplaced = Asset->Import(Whole.ToSharedRef()) && Asset->GetImage() != Before;
	if (!TestTrue(TEXT("the image before has its fetch in flight, and the asset hands out another"), bInFlight && bReplaced))
	{
		Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		Asset->MarkAsGarbage();
		return false;
	}
	TFuture<void> Lander = Async(EAsyncExecution::Thread, [Held]()
	{
		FPlatformProcess::Sleep(0.5f);
		Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
	});
	FObjectSaveContextData SaveContextData;
	Asset->PreSave(FObjectPreSaveContext(SaveContextData));
	const bool bLandedAtItsReturn = OfTheBefore.IsCompleted();
	Lander.Wait();
	TestTrue(TEXT("its PreSave waits for the fetch over the image it replaced: at its return the fetch has landed, every held read landed"),
		bLandedAtItsReturn && !Before->HasFetchInFlight() && Held->NumHeld() == 0);
	Asset->MarkAsGarbage();
	return true;
}

// A dedicated server loads the asset and the user data that names it: a server evaluates the rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetLoadsForServer,
	"RigLogic5.DNA3.Asset.TheAssetAndItsUserDataLoadForAServer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetLoadsForServer::RunTest(const FString& Parameters)
{
	TestTrue(TEXT("both classes load for a server"), GetDefault<UDNA3Asset>()->NeedsLoadForServer() && GetDefault<UDNA3AssetUserData>()->NeedsLoadForServer());
	return true;
}

// The asset's resource size counts what it holds of its image: a whole image's bytes; a streamed image's resident units,
// more behind a fetch that landed, and none of its units while a locked image stands.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetResourceSize,
	"RigLogic5.DNA3.Asset.ItsResourceSizeCountsAWholeImageAndAStreamedImagesResidentUnits",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetResourceSize::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const TSharedPtr<FDNA3Image> Whole = Bytes.IsEmpty() ? nullptr : ImportImage(*this, TArray<uint8>(Bytes));
	UDNA3Asset* NoImage = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	UDNA3Asset* WholeAsset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Streamed = Whole.IsValid() && WholeAsset->Import(Whole.ToSharedRef()) ? MakeHeldAsset(Whole.ToSharedRef(), Bytes, Held) : nullptr;
	if (!TestNotNull(TEXT("an asset takes the whole image, and another hands it out streamed from the held source"), Streamed))
	{
		NoImage->MarkAsGarbage();
		WholeAsset->MarkAsGarbage();
		return false;
	}
	const SIZE_T OfNoImage = NoImage->GetResourceSizeBytes(EResourceSizeMode::Exclusive);
	TestTrue(TEXT("a whole image's asset counts its bytes"), WholeAsset->GetResourceSizeBytes(EResourceSizeMode::Exclusive) >= OfNoImage + static_cast<SIZE_T>(Bytes.Num()));
	const SIZE_T AtTheInlineUnits = Streamed->GetResourceSizeBytes(EResourceSizeMode::Exclusive);
	SIZE_T WhileLocked = 0;
	const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
	{
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Streamed->GetImage()->TryLockToFetch();
		Locked.ExpectFetch(Fetched).Fetch(nullptr, Fetched);
		Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		WhileLocked = Streamed->GetResourceSizeBytes(EResourceSizeMode::Exclusive);
		Locked.Commit();
	}
	const SIZE_T BehindTheFetch = Streamed->GetResourceSizeBytes(EResourceSizeMode::Exclusive);
	TestTrue(TEXT("a streamed image's asset counts its inline units, none of its units while a locked image stands, and more behind a fetch"),
		AtTheInlineUnits > OfNoImage && WhileLocked < AtTheInlineUnits && BehindTheFetch > AtTheInlineUnits && Fetched.IsCompleted());
	for (UDNA3Asset* Each : {NoImage, WholeAsset, Streamed})
	{
		Each->MarkAsGarbage();
	}
	return true;
}

// While a locked image stands, the asset's resource size counts the resident units its holder recorded at its take: the
// same size as with no locked image standing, every unit resident.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetResourceSizeWhileLocked,
	"RigLogic5.DNA3.Asset.TheSizeHoldsTheResidentUnitsWhileATaskHoldsTheLock",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetResourceSizeWhileLocked::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const TSharedPtr<FDNA3Image> Whole = Bytes.IsEmpty() ? nullptr : ImportImage(*this, TArray<uint8>(Bytes));
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Streamed = Whole.IsValid() ? MakeHeldAsset(Whole.ToSharedRef(), Bytes, Held) : nullptr;
	if (!TestNotNull(TEXT("an asset hands the image out streamed from the held source"), Streamed))
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = Streamed->GetImage();
	const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
	uint64 Resident = 0;
	{
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image->TryLockToFetch();
		Locked.ExpectFetch(Fetched).Fetch(nullptr, Fetched);
		Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		Locked.Commit();
		Resident = ResidentSizeOf(Locked);
		Image->SetResidentSize(Resident);
	}
	const SIZE_T Unlocked = Streamed->GetResourceSizeBytes(EResourceSizeMode::Exclusive);
	SIZE_T WhileLocked = 0;
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Image->TryLock();
		WhileLocked = Locked.IsValid() ? Streamed->GetResourceSizeBytes(EResourceSizeMode::Exclusive) : 0;
	}
	TestTrue(TEXT("every unit resident, the size while a locked image stands is the size with none standing"),
		Fetched.IsCompleted() && Resident > 0u && Image->GetResidentSize() == Resident && WhileLocked == Unlocked);
	Streamed->MarkAsGarbage();
	return true;
}

#if STATS
// A cook's validation reads the asset's own image: the Image category's peak rises across it no more than across the
// same validation of that image asked directly.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookValidationCopiesNoImage,
	"RigLogic5.DNA3.Cook.ACooksValidationCopiesNoImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookValidationCopiesNoImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("an asset takes the authored image"), Rig.Image.IsValid() && Asset->Import(Rig.Image.ToSharedRef())))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	// The category is the module's, shared with every image of the process: an allocation another task makes in the
	// window only raises a rise, so the least of three is taken.
	FDNA3MemoryResource* Images = FDNA3Module::Get().GetMemoryResources()->Get(EDNA3MemoryCategory::Image);
	const auto PeakRiseAcross = [Images](const TFunctionRef<void()> Validate)
	{
		uint64 Least = MAX_uint64;
		for (int32 Run = 0; Run < 3; ++Run)
		{
			Images->ResetPeak();
			const uint64 Before = Images->GetCount().LiveBytes;
			Validate();
			Least = FMath::Min(Least, Images->GetCount().PeakBytes - Before);
		}
		return Least;
	};
	const uint64 Direct = PeakRiseAcross([&Rig]() { UE::DNA3Module::ValidateForImport(Rig.Image->TryLock()); });
	bool bPassed = false;
	const uint64 OfTheCook = PeakRiseAcross([Asset, &bPassed]() { bPassed = FDNA3AssetTestSeam::ValidateForCook(*Asset).IsEmpty(); });
	AddInfo(FString::Printf(TEXT("the Image category's peak rise: %llu bytes asked directly, %llu across the cook's validation"), Direct, OfTheCook));
	TestTrue(TEXT("the cook's validation passes the image and allocates no image of its own"), bPassed && OfTheCook <= Direct);
	Asset->MarkAsGarbage();
	return true;
}
#endif

namespace UE::RL5Module::StreamedAssetTests
{
	// GWarn while it stands. Each ask of ReceivedUserCancel - a save asks behind each of its steps and
	// ahead of every export it writes - runs Between, and from the CancelFrom-th ask on (counted from 0)
	// answers true.
	class FAskedFeedback final : public FFeedbackContext
	{
	public:
		FAskedFeedback(int32 InCancelFrom, TFunction<void()> InBetween)
			: Previous(GWarn)
			, CancelFrom(InCancelFrom)
			, Between(MoveTemp(InBetween))
		{
			GWarn = this;
		}

		virtual ~FAskedFeedback() override
		{
			GWarn = Previous;
		}

		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			Previous->Serialize(V, Verbosity, Category);
		}

		virtual bool ReceivedUserCancel() override
		{
			if (Between)
			{
				Between();
			}
			return NumAsks++ >= CancelFrom;
		}

		int32 NumAsks = 0;

	private:
		FFeedbackContext* Previous;
		int32 CancelFrom;
		TFunction<void()> Between;
	};

	static const TCHAR* const NoStoredLayoutPackage = TEXT("/Temp/RigLogic5Tests/NoStoredLayoutKept");

	// The root, a second asset and an inner object of the root, of the package under NoStoredLayoutPackage.
	static bool FindNoStoredLayoutObjects(UPackage* Package, TArray<UDNA3Asset*>& OutObjects)
	{
		UDNA3Asset* Root = Package != nullptr ? FindObject<UDNA3Asset>(Package, TEXT("NoStoredLayoutKept")) : nullptr;
		OutObjects = {Root, Package != nullptr ? FindObject<UDNA3Asset>(Package, TEXT("NoStoredLayoutKeptSecond")) : nullptr, Root != nullptr ? FindObject<UDNA3Asset>(Root, TEXT("Inner")) : nullptr};
		return !OutObjects.Contains(nullptr);
	}

	static void DropNoStoredLayoutObjects(FAutomationTestBase& Test, UPackage* Package, TConstArrayView<UDNA3Asset*> Objects)
	{
		for (UDNA3Asset* Object : Objects)
		{
			if (Object != nullptr)
			{
				Object->ClearFlags(RF_Public | RF_Standalone);
				Object->MarkAsGarbage();
			}
		}
		if (Package != nullptr)
		{
			ResetLoaders(Package);
		}
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	}
}

// No object of a saved package keeps a stored layout behind its save, the stored layout a linker holds living to its write: a second
// asset of the package and an inner object of its root hold no stored byte behind a save, a failed save and a
// cancelled one, the bytes counted; a save over the loaded file, a save with no linker of each object at every
// ask of it, writes a package that loads back with every image.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetNoObjectKeepsAStoredLayout,
	"RigLogic5.DNA3.Asset.NoObjectOfASavedPackageKeepsAStoredLayoutBehindItsSave",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetNoObjectKeepsAStoredLayout::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const TSharedPtr<FDNA3Image> Image = Bytes.IsEmpty() ? nullptr : ImportImage(*this, TArray<uint8>(Bytes));
	if (!TestTrue(TEXT("the image loads"), Image.IsValid()))
	{
		return false;
	}
	const FString Filename = FPackageName::LongPackageNameToFilename(NoStoredLayoutPackage, FPackageName::GetAssetPackageExtension());
	IFileManager::Get().Delete(*Filename, false, false, true);
	UPackage* Package = CreatePackage(NoStoredLayoutPackage);
	TArray<UDNA3Asset*> Objects;
	{
		UDNA3Asset* Root = NewObject<UDNA3Asset>(Package, TEXT("NoStoredLayoutKept"), RF_Public | RF_Standalone);
		Objects = {Root, NewObject<UDNA3Asset>(Package, TEXT("NoStoredLayoutKeptSecond"), RF_Public | RF_Standalone), NewObject<UDNA3Asset>(Root, TEXT("Inner"), RF_Public)};
	}
	if (!TestFalse(TEXT("the root, a second asset and an inner object of the root take the image"),
		Objects.ContainsByPredicate([&Image](UDNA3Asset* Object) { return !Object->Import(Image.ToSharedRef()); })))
	{
		DropNoStoredLayoutObjects(*this, Package, Objects);
		return false;
	}
	const auto KeepNoStoredLayout = [&Objects, &Bytes]()
	{
		return !Objects.ContainsByPredicate([&Bytes](const UDNA3Asset* Object) { return !HoldsOneWholeImage(*Object, Bytes); });
	};
	// A save with no linker of each object: at every ask, ahead of and behind each export the save writes.
	const auto SaveEachWithNoLinker = [&Objects]()
	{
		for (UDNA3Asset* Object : Objects)
		{
			TArray<uint8> Record;
			FMemoryWriter Writer(Record, true);
			FObjectAndNameAsStringProxyArchive Saving(Writer, false);
			Object->Serialize(Saving);
		}
	};

	TestTrue(TEXT("a save saves, and no object keeps a stored layout"), SaveOver(*Objects[0], Filename) && KeepNoStoredLayout());
	DropNoStoredLayoutObjects(*this, Package, Objects);
	Package = LoadPackage(nullptr, NoStoredLayoutPackage, LOAD_None);
	if (!TestTrue(TEXT("the package loads back with every object, each holding one image"), FindNoStoredLayoutObjects(Package, Objects) && KeepNoStoredLayout()))
	{
		DropNoStoredLayoutObjects(*this, Package, Objects);
		IFileManager::Get().Delete(*Filename, false, false, true);
		return false;
	}

	int32 NumAsks = 0;
	{
		FAskedFeedback Asked(MAX_int32, SaveEachWithNoLinker);
		TestTrue(TEXT("a save over the loaded file, saves with no linker at its asks, saves, and no object keeps a stored layout"), SaveOver(*Objects[0], Filename) && KeepNoStoredLayout());
		NumAsks = Asked.NumAsks;
	}

	const FString Held = FPaths::Combine(FPaths::GetPath(Filename), TEXT("NoStoredLayoutKeptHeld.uasset"));
	if (TestTrue(TEXT("a file to hold open is written"), FFileHelper::SaveArrayToFile(TArray<uint8>({0u}), *Held)))
	{
		{
			const TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*Held));
			AddExpectedErrorPlain(TEXT("NoStoredLayoutKeptHeld"), EAutomationExpectedErrorFlags::Contains, 0);
			AddExpectedMessagePlain(TEXT("NoStoredLayoutKeptHeld"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
			TestTrue(TEXT("a failed save fails, and no object keeps a stored layout"), Reader.IsValid() && !SaveOver(*Objects[0], Held) && KeepNoStoredLayout());
		}
		TestTrue(TEXT("the held file is removed"), IFileManager::Get().Delete(*Held, false, false, true));
	}

	{
		// At its last ask, behind its exports and its read of the payloads: a cancel at its first ask ends
		// the process in the engine's own structured archive check.
		FAskedFeedback Cancelling(NumAsks - 1, nullptr);
		FSavePackageArgs Arguments;
		Arguments.TopLevelFlags = RF_Public | RF_Standalone;
		const FSavePackageResultStruct Result = UPackage::Save(Package, Objects[0], *Filename, Arguments);
		TestTrue(TEXT("a save cancelled at its last ask is cancelled, and no object keeps a stored layout"), Result.Result == ESavePackageResult::Canceled && KeepNoStoredLayout());
	}

	DropNoStoredLayoutObjects(*this, Package, Objects);
	Package = LoadPackage(nullptr, NoStoredLayoutPackage, LOAD_None);
	TestTrue(TEXT("the package the save over the loaded file wrote loads back with every object, each holding one image"), FindNoStoredLayoutObjects(Package, Objects) && KeepNoStoredLayout());
	DropNoStoredLayoutObjects(*this, Package, Objects);
	TestTrue(TEXT("the package's file is removed"), IFileManager::Get().Delete(*Filename, false, false, true));
	// The failed and the cancelled saves leave their temporary files in the project's Saved directory.
	TArray<FString> Left;
	IFileManager::Get().FindFiles(Left, *FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("NoStoredLayoutKept*.tmp")), true, false);
	for (const FString& Name : Left)
	{
		TestTrue(TEXT("a save's temporary file is removed"), IFileManager::Get().Delete(*FPaths::Combine(FPaths::ProjectSavedDir(), Name), false, false, true));
	}
	return true;
}

// A payload that runs past its package's file is refused by the initialization's batch read of the package's file,
// with no read past the file: the asset hands out no image, one error line says why, and the linker is left in
// no error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAPayloadPastItsFileIsRefused,
	"RigLogic5.DNA3.Asset.APayloadPastItsFileIsRefusedAndTheLinkerLeftAsFound",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAPayloadPastItsFileIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	FStreamedAsset Stored;
	AddExpectedErrorPlain(TEXT("the stored image does not read from its package"), EAutomationExpectedErrorFlags::Contains, 1);
	if (!StoreWithTheLastPayloadShort(*this, Stored, TEXT("PayloadPastTheFile"), Bytes))
	{
		return false;
	}
	const FLinkerLoad* Linker = Stored.Asset->GetLinker();
	TestFalse(TEXT("the asset hands out no image"), Stored.Asset->GetImage().IsValid());
	if (TestNotNull(TEXT("its package keeps its linker"), Linker))
	{
		TestFalse(TEXT("its package's linker in no error"), Linker->IsError());
	}
	return true;
}

// Under the linker of its package, an export whose size its export map claims past the file is held to the
// file: inline data the file does not hold is refused ahead of any allocation for it, the linker left in no error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAnExportIsHeldToItsFile,
	"RigLogic5.DNA3.Asset.AnExportClaimedPastItsFileIsHeldToTheFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAnExportIsHeldToItsFile::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	FStreamedAsset Stored;
	if (Bytes.IsEmpty() || !Stored.Store(*this, TEXT("ExportHeld"), Bytes))
	{
		return false;
	}
	FLinkerLoad* Linker = Stored.Asset->GetLinker();
	const TSharedPtr<FDNA3Image> Whole = FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes)).Image;
	const TSharedPtr<FDNA3ImageBulkData> StoredLayout = Whole.IsValid() ? FDNA3ImageBulkData::Create(*Whole) : nullptr;
	if (Linker == nullptr)
	{
		AddError(TEXT("the loaded asset has no linker of its package"));
		return false;
	}
	if (!TestTrue(TEXT("the loaded asset's linker holds its export, and the image's stored layout is created"), Linker->ExportMap.IsValidIndex(Stored.Asset->GetLinkerIndex()) && StoredLayout.IsValid()))
	{
		return false;
	}
	FLayout Layout(*StoredLayout);
	Layout.NumInlineData = 1 << 26;
	Layout.Linker = Linker;
	FObjectExport& Export = Linker->ExportMap[Stored.Asset->GetLinkerIndex()];
	const int64 SerialSize = Export.SerialSize;
	Export.SerialSize = MAX_int64 / 4;
	bool bError = true;
	const TSharedRef<FDNA3ImageBulkData> Loaded = LoadLayout(Layout, Stored.Asset, FDNA3AssetCustomVersion::LatestVersion, bError);
	Export.SerialSize = SerialSize;
	TestEqual(TEXT("inline data past the file is refused with its sentence"), Loaded->GetLoadError(),
		FString(TEXT("the stored image's layout is refused: it names inline data its archive does not hold; import or convert the asset again")));
	TestTrue(TEXT("the image's bulk data holds nothing, and the linker's archive is in no error of its own"), HoldsNothing(*Loaded) && !bError);
	return true;
}

// A unit past the inline data that breaks the unit layout. Whole in an editor the load refuses it: no image, the
// initialization's one line. Under a.RigLogic5.StreamInEditor the load validates the inline data alone and hands out the
// streamed image, which a cook refuses; the residency refuses the unit behind the fetch that brought it, with its one line and no
// rig, and the asset hands out its image still.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetABrokenPayloadIsRefusedAtTheLoadWholeAndBehindItsFetch,
	"RigLogic5.DNA3.Asset.ABrokenPayloadIsRefusedAtTheLoadWholeAndBehindItsFetchStreamed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetABrokenPayloadIsRefusedAtTheLoadWholeAndBehindItsFetch::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const int32 BreakingWord = Bytes.IsEmpty() ? INDEX_NONE : FindBreakingWordPastTheInlineData(Bytes);
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs)
		|| !TestTrue(TEXT("a word of a unit past the inline data breaks the unit layout"), BreakingWord != INDEX_NONE))
	{
		return false;
	}
	const auto BreakTheWord = [BreakingWord](TArrayView<uint8> Image) { FMemory::Memset(Image.GetData() + BreakingWord, 0xFF, 8); };
	const auto Break = [&Bytes, &BreakTheWord](TArray<uint8>& File) { return PatchStoredLayout(File, Bytes, BreakTheWord); };
	{
		FStreamedAsset Whole;
		AddExpectedErrorPlain(TEXT("the stored image fails the unit layout gate"), EAutomationExpectedErrorFlags::Contains, 1);
		TestTrue(TEXT("whole in an editor, the load refuses it: no image"), Whole.Store(*this, TEXT("WholeBroken"), Bytes, Break) && !Whole.Asset->GetImage().IsValid());
	}

	const FStreamInEditor AsAGame;
	FStreamedAsset Streamed;
	if (!TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable)
		|| !Streamed.Store(*this, TEXT("StreamedBroken"), Bytes, Break))
	{
		return false;
	}
	const TSharedPtr<const FDNA3Image> Image = Streamed.Asset->GetImage();
	if (!TestTrue(TEXT("streamed, the load validates the inline data alone: a streamed image holding its inline data alone"), Image.IsValid() && Image->IsStreamed() && HoldsTheInlineUnitsAlone(Image->TryLock())))
	{
		return false;
	}
	TArray<uint8> Cooked;
	AddExpectedErrorPlain(Streamed.Asset->GetPathName() + TEXT(": the image is not cooked: the editor streams its image"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("a cook started from that editor refuses the streamed image: it writes no unit no validation read"), CookSave(*Streamed.Asset, Cooked));
	AddExpectedErrorPlain(Streamed.Asset->GetPathName() + TEXT(": the DNA3 asset's image fails the unit layout gate behind its fetch"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Streamed.Asset);
	TSharedPtr<FRL5SharedRig> Shared = MoveTemp(Taken.Rig);
	if (!Shared.IsValid() && WaitUntil([&Image]() { return !Image->HasFetchInFlight(); }))
	{
		Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Streamed.Asset);
		Shared = MoveTemp(Taken.Rig);
	}
	TestTrue(TEXT("behind its fetch the residency refuses it: no rig, Resident, the rig's verdict Ok, and the asset hands out its image still"),
		!Shared.IsValid() && Taken.Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Taken.Result) && Streamed.Asset->GetImage() == Image);
	return true;
}

// Under a.RigLogic5.StreamInEditor a load reads no payload: a payload past its package's file, which the read of
// a whole image refuses, leaves the load handing out a streamed image of its inline data alone, with no error line,
// and the asset keeps no payload byte.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAStreamingLoadReadsNoPayload,
	"RigLogic5.DNA3.Asset.UnderTheConsoleVariableALoadReadsNoPayload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAStreamingLoadReadsNoPayload::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	if (Bytes.IsEmpty() || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
	{
		return false;
	}
	FStreamedAsset Stored;
	if (!StoreWithTheLastPayloadShort(*this, Stored, TEXT("StreamedPayloadPastTheFile"), Bytes))
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = Stored.Asset->GetImage();
	const TSharedRef<const FDNA3ImageBulkData> Kept = FDNA3AssetTestSeam::GetBulkData(*Stored.Asset);
	TestTrue(TEXT("the asset hands out a streamed image of its inline data alone and keeps no payload byte"),
		Image.IsValid() && Image->IsStreamed() && HoldsTheInlineUnitsAlone(Image->TryLock()) && Kept->GetNumPayloads() > 0 && CountStoredBytesHeld(*Stored.Asset) == Kept->GetInlineData().Num());
	return true;
}

namespace UE::RL5Module::StreamedAssetTests
{
	// Stored's streamed image of Bytes, of which no fetch reads the coarsest LOD's payload Short: a fetch of that payload's
	// units lands inside the call, no read in flight, commits Failed and leaves the image as it was, the payload not loaded;
	// a fetch of every unit behind it brings each unit of the other payloads and none of that one.
	static void TestTheFetchOfThePayloadIsRefused(FAutomationTestBase& Test, const FStreamedAsset& Stored, TConstArrayView<uint8> Bytes, int32 Short)
	{
		using EStatus = n2io::ReadResult::Status;

		const TSharedPtr<FDNA3Image> Image = Stored.Asset->GetImage();
		const TSharedRef<const FDNA3ImageBulkData> Kept = FDNA3AssetTestSeam::GetBulkData(*Stored.Asset);
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image->TryLockToFetch();
		const TArray<FUnitState> Before = UnitsOf(Locked);
		const uint64 ResidentBefore = ResidentSizeOf(Locked);
		const TArray<FUnitExtent> Extents = ExtentsOf(Bytes);
		// The payload each unit lies in, in the units' order.
		TArray<int32> PayloadOf;
		for (const FUnitExtent& Extent : Extents)
		{
			const TOptional<FDNA3FoundRange> Found = Kept->FindRange(Extent.Offset);
			PayloadOf.Add(Found.IsSet() ? Found->Range->Payload : MAX_int32);
		}
		if (!Test.TestTrue(TEXT("every unit lies in a range, in the units' order"), Before.Num() == Extents.Num() && !PayloadOf.Contains(MAX_int32) && PayloadOf.Contains(Short)))
		{
			return;
		}

		const dna3::filters::LODFilter OfThatPayload(static_cast<uint32>(Short), static_cast<uint32>(Short), nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		const UE::Tasks::FTaskEvent Refused(UE_SOURCE_LOCATION);
		Locked.ExpectFetch(Refused).Fetch(&OfThatPayload, Refused);
		const bool bAtOnce = Refused.IsCompleted() && !Image->HasFetchInFlight();
		const bool bRefusedLanded = WaitUntil([&Refused]() { return Refused.IsCompleted(); });
		const EStatus RefusedCommit = Locked.Commit();
		Test.TestTrue(TEXT("a fetch of that payload's units reads nothing: it lands inside the call, no read in flight, commits Failed, and the image is as it was, the payload not loaded"),
			bAtOnce && bRefusedLanded && RefusedCommit == EStatus::Failed && UnitsOf(Locked) == Before && ResidentSizeOf(Locked) == ResidentBefore && !Kept->GetPayload(Short).IsBulkDataLoaded());

		const UE::Tasks::FTaskEvent Every(UE_SOURCE_LOCATION);
		Locked.ExpectFetch(Every).Fetch(nullptr, Every);
		const bool bLanded = WaitUntil([&Every]() { return Every.IsCompleted(); });
		const EStatus EveryCommit = Locked.Commit();
		const TArray<FUnitState> After = UnitsOf(Locked);
		bool bAsHeld = bLanded && After.Num() == Before.Num();
		int32 NumArrived = 0;
		for (int32 Index = 0; bAsHeld && Index < After.Num(); ++Index)
		{
			const bool bPastTheFile = PayloadOf[Index] == Short;
			NumArrived += !bPastTheFile && Before[Index].Status != n2io::UnitStatus::Ready ? 1 : 0;
			bAsHeld = After[Index] == (bPastTheFile ? Before[Index] : Before[Index].AsReady());
		}
		Test.TestTrue(TEXT("a fetch of every unit lands Failed: each unit of a payload the file holds arrives, none of the one past it, no read left in flight"),
			bAsHeld && NumArrived > 0 && EveryCommit == EStatus::Failed && !Image->HasFetchInFlight());
	}
}

// Under a.RigLogic5.StreamInEditor a fetch reads nothing of a payload past its package's file: the fetch of its units
// lands inside the call, no read in flight, commits Failed and leaves the image as it was; a fetch of every unit behind
// it brings each unit of the payloads the file holds and none of that one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAFetchPastItsFileIsRefused,
	"RigLogic5.DNA3.Asset.AFetchOfAPayloadPastItsFileIsRefusedAndTheImageLeftAsItWas",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAFetchPastItsFileIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	if (Bytes.IsEmpty() || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
	{
		return false;
	}
	FStreamedAsset Stored;
	if (!StoreWithTheLastPayloadShort(*this, Stored, TEXT("FetchPastTheFile"), Bytes))
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = Stored.Asset->GetImage();
	const TSharedRef<const FDNA3ImageBulkData> Kept = FDNA3AssetTestSeam::GetBulkData(*Stored.Asset);
	// The payload past the file, found from the file's length on disk.
	const int64 FileSize = IFileManager::Get().FileSize(*Stored.GetFilename());
	int32 Short = INDEX_NONE;
	int32 NumShort = 0;
	for (int32 Payload = 0; Payload < Kept->GetNumPayloads(); ++Payload)
	{
		const FByteBulkData& OfTheFile = Kept->GetPayload(Payload);
		if (OfTheFile.GetBulkDataOffsetInFile() + OfTheFile.GetBulkDataSize() > FileSize)
		{
			Short = Payload;
			++NumShort;
		}
	}
	// The coarsest LOD's payload, the last the save writes: its one-LOD filter admits units of no other payload.
	if (!TestTrue(TEXT("the asset hands out a streamed image of its inline data alone, and the one payload past its file is the coarsest LOD's"),
		Image.IsValid() && Image->IsStreamed() && HoldsTheInlineUnitsAlone(Image->TryLock()) && FileSize > 0 && NumShort == 1 && Short == Kept->GetNumPayloads() - 1))
	{
		return false;
	}

	TestTheFetchOfThePayloadIsRefused(*this, Stored, Bytes, Short);
	return true;
}

namespace UE::RL5Module::StreamedAssetTests
{
	// Under a.RigLogic5.StreamInEditor, Bytes stored whole as Name, the coarsest LOD's payload of the asset Stored loads held
	// to a file of the length LengthOf gives for it; its index, INDEX_NONE where the load hands out no streamed image of its
	// inline data alone.
	static int32 StoreWithTheLastPayloadHeldTo(FAutomationTestBase& Test, FStreamedAsset& Stored, const TCHAR* Name, TConstArrayView<uint8> Bytes,
		TFunctionRef<int64(const FByteBulkData&)> LengthOf)
	{
		if (Bytes.IsEmpty() || !Stored.Store(Test, Name, Bytes))
		{
			return INDEX_NONE;
		}
		const TSharedPtr<FDNA3Image> Image = Stored.Asset->GetImage();
		const TSharedRef<const FDNA3ImageBulkData> Kept = FDNA3AssetTestSeam::GetBulkData(*Stored.Asset);
		const int32 Last = Kept->GetNumPayloads() - 1;
		if (!Test.TestTrue(TEXT("the asset hands out a streamed image of its inline data alone, its coarsest LOD's payload in its file and held to it"),
			Image.IsValid() && Image->IsStreamed() && HoldsTheInlineUnitsAlone(Image->TryLock()) && Last >= 0 && !Kept->GetPayload(Last).IsBulkDataLoaded()
			&& Kept->GetPayload(Last).GetBulkDataSize() > 16 && Kept->IsHeldToItsFile(Last)))
		{
			return INDEX_NONE;
		}
		FDNA3AssetTestSeam::HoldToFileLength(*Stored.Asset, Last, LengthOf(Kept->GetPayload(Last)));
		return Last;
	}

	// The read of Stored's whole image is refused, with the initialization's one line.
	static void TestTheWholeReadIsRefused(FAutomationTestBase& Test, const FStreamedAsset& Stored)
	{
		Test.AddExpectedErrorPlain(TEXT("the stored image does not read from its package"), EAutomationExpectedErrorFlags::Contains, 1);
		Test.TestFalse(TEXT("the read of the whole image is refused"), FDNA3AssetTestSeam::ReadWhole(FDNA3AssetTestSeam::GetBulkData(*Stored.Asset)).IsSet());
	}
}

// A payload whose load knows no length of its file, as where its read handle gives none, is read by no fetch and by no
// read of the whole image, though its file holds it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAPayloadOfNoKnownFileLengthIsRefused,
	"RigLogic5.DNA3.Asset.AFetchOfAPayloadOfNoKnownFileLengthIsRefusedAndTheImageLeftAsItWas",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAPayloadOfNoKnownFileLengthIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	if (!TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
	{
		return false;
	}
	FStreamedAsset Stored;
	const int32 Last = StoreWithTheLastPayloadHeldTo(*this, Stored, TEXT("FetchOfNoFileLength"), Bytes, [](const FByteBulkData&) { return static_cast<int64>(INDEX_NONE); });
	if (Last == INDEX_NONE)
	{
		return false;
	}
	TestTheFetchOfThePayloadIsRefused(*this, Stored, Bytes, Last);
	TestTheWholeReadIsRefused(*this, Stored);
	return true;
}

// A payload is held to its own file's length, not to its package's: one running 16 bytes past its own file's end, as a
// payload of a separate file shorter than its range, is read by no fetch and by no read of the whole image, though its
// package's file holds those bytes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetAPayloadPastItsOwnFileIsRefused,
	"RigLogic5.DNA3.Asset.AFetchOfAPayloadPastItsOwnFileIsRefusedWhereItsPackagesFileHoldsIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetAPayloadPastItsOwnFileIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	if (!TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
	{
		return false;
	}
	FStreamedAsset Stored;
	const auto SixteenShort = [](const FByteBulkData& Payload) { return Payload.GetBulkDataOffsetInFile() + Payload.GetBulkDataSize() - 16; };
	const int32 Last = StoreWithTheLastPayloadHeldTo(*this, Stored, TEXT("FetchPastItsOwnFile"), Bytes, SixteenShort);
	if (Last == INDEX_NONE)
	{
		return false;
	}
	const FByteBulkData& Payload = FDNA3AssetTestSeam::GetBulkData(*Stored.Asset)->GetPayload(Last);
	TestTrue(TEXT("its package's file holds the payload whole"), Payload.GetBulkDataOffsetInFile() + Payload.GetBulkDataSize() <= IFileManager::Get().FileSize(*Stored.GetFilename()));
	TestTheFetchOfThePayloadIsRefused(*this, Stored, Bytes, Last);
	TestTheWholeReadIsRefused(*this, Stored);
	return true;
}

// A save of a streamed image's package waits for its fetches' reads to land, cancelling none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetASaveWaitsForTheFetchesOfAStreamedImage,
	"RigLogic5.DNA3.Asset.ASaveOfAStreamedImagesPackageWaitsForItsFetches",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetASaveWaitsForTheFetchesOfAStreamedImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	if (Bytes.IsEmpty() || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
	{
		return false;
	}

	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("StreamedSaved"), Bytes))
	{
		return false;
	}
	if (!TestTrue(TEXT("the asset hands out a streamed image"), Stored.Asset->GetImage().IsValid() && Stored.Asset->GetImage()->IsStreamed()))
	{
		return false;
	}
	// Handed out over a source that holds every read until the test lands it, a fetch's reads stay in flight across a
	// PreSave unless it waits for them.
	FHeldByteSource* Held = new FHeldByteSource(Bytes);
	const TSharedPtr<FDNA3Image> Image = FDNA3ImageTestSeam::Load(TConstArrayView<uint8>(Bytes).Left(ManifestLength(Bytes)), TUniquePtr<FDNA3ByteSource>(Held)).Image;
	FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image.IsValid() ? Image->TryLockToFetch() : FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
	const bool bTheInlineUnits = FetchTheInlineUnits(Locked, Held);
	Locked = FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
	if (!TestTrue(TEXT("an image over the held source loads, its inline units landed as its asset's load lands them"), bTheInlineUnits))
	{
		return false;
	}
	Held->StartTheRecord();
	FDNA3AssetTestSeam::HandOut(*Stored.Asset, Image.ToSharedRef());
	// The game thread waits inside the asset's PreSave alone, then inside a whole save, each over a fetch of its own -
	// the coarsest LOD's units, then the rest; another thread lands the reads, half a second on, which the test's game
	// thread touches no more until that thread has returned. A fetch's event is complete at PreSave's return only where
	// PreSave waited for it or ended the reads, and every unit the fetches asked is resident behind them only where they
	// landed, not cancelled.
	const dna3::filters::LODFilter Coarsest(2u, 2u, nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	const UE::Tasks::FTaskEvent OfTheCoarsest(UE_SOURCE_LOCATION);
	Image->TryLockToFetch().ExpectFetch(OfTheCoarsest).Fetch(&Coarsest, OfTheCoarsest);
	if (!TestTrue(TEXT("a fetch's reads are held in flight"), !OfTheCoarsest.IsCompleted() && Held->NumHeld() > 0))
	{
		// No read stays held behind the test, so the asset can go.
		Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		return false;
	}
	const auto LandLater = [Held]()
	{
		return Async(EAsyncExecution::Thread, [Held]()
		{
			FPlatformProcess::Sleep(0.5f);
			Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		});
	};
	TFuture<void> Lander = LandLater();
	FObjectSaveContextData SaveContextData;
	Stored.Asset->PreSave(FObjectPreSaveContext(SaveContextData));
	const bool bLandedAtItsReturn = OfTheCoarsest.IsCompleted();
	Lander.Wait();
	TestTrue(TEXT("its PreSave waits for the reads to land: at its return the fetch has landed, every held read landed"),
		bLandedAtItsReturn && !Image->HasFetchInFlight() && Held->NumHeld() == 0);
	const UE::Tasks::FTaskEvent OfTheRest(UE_SOURCE_LOCATION);
	Image->TryLockToFetch().ExpectFetch(OfTheRest).Fetch(nullptr, OfTheRest);
	const bool bTheRestHeld = !OfTheRest.IsCompleted() && Held->NumHeld() > 0;
	Lander = LandLater();
	const bool bSaved = SaveOver(*Stored.Asset, Stored.GetFilename());
	const bool bTheRestLandedAtItsReturn = OfTheRest.IsCompleted();
	Lander.Wait();
	const TArray<FUnitState> Units = UnitsOf(Image->TryLockToFetch());
	TestTrue(TEXT("a save over its file across the reads of the rest saves behind their landing, nothing in flight, and every unit both fetches asked is resident"),
		bTheRestHeld && bSaved && bTheRestLandedAtItsReturn && !Image->HasFetchInFlight() && Held->NumHeld() == 0 && Units.Num() > 0
		&& NumWithStatus(Units, n2io::UnitStatus::Ready) == Units.Num());
	return true;
}

namespace UE::RL5Module::StreamedAssetTests
{
	static const TCHAR* const TimedPackages = TEXT("/Temp/RigLogic5Tests/TimedLoad");

	static FString TimedPackageName(int32 Index)
	{
		return FString::Printf(TEXT("%s%d"), TimedPackages, Index);
	}

	static FString TimedFilename(int32 Index)
	{
		return FPackageName::LongPackageNameToFilename(TimedPackageName(Index), FPackageName::GetAssetPackageExtension());
	}

	// NumAssets packages of one asset of ImageBytes each, saved, the assets dropped from memory.
	static bool SaveTimedPackages(FAutomationTestBase& Test, TConstArrayView<uint8> ImageBytes, int32 NumAssets)
	{
		const TSharedPtr<FDNA3Image> Image = ImportImage(Test, TArray<uint8>(ImageBytes));
		bool bSaved = Image.IsValid();
		TArray<TWeakObjectPtr<UDNA3Asset>> InMemory;
		for (int32 Index = 0; bSaved && Index < NumAssets; ++Index)
		{
			IFileManager::Get().Delete(*TimedFilename(Index), false, false, true);
			UPackage* Package = CreatePackage(*TimedPackageName(Index));
			UDNA3Asset* Asset = NewObject<UDNA3Asset>(Package, TEXT("TimedLoad"), RF_Public | RF_Standalone);
			InMemory.Add(Asset);
			FSavePackageArgs Arguments;
			Arguments.TopLevelFlags = RF_Public | RF_Standalone;
			bSaved = Asset->Import(Image.ToSharedRef()) && UPackage::SavePackage(Package, Asset, *TimedFilename(Index), Arguments);
			Asset->ClearFlags(RF_Public | RF_Standalone);
		}
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		const bool bGone = !InMemory.ContainsByPredicate([](const TWeakObjectPtr<UDNA3Asset>& Asset) { return Asset.IsValid(); });
		return Test.TestTrue(TEXT("the assets take the image, their packages save and the assets leave memory"), bSaved && bGone);
	}

	static UDNA3Asset* LoadTimedAsset(int32 Index)
	{
		UPackage* Package = LoadPackage(nullptr, *TimedPackageName(Index), LOAD_None);
		return Package != nullptr ? FindObject<UDNA3Asset>(Package, TEXT("TimedLoad")) : nullptr;
	}

	static void DropTimedPackages(FAutomationTestBase& Test, int32 NumAssets)
	{
		for (int32 Index = 0; Index < NumAssets; ++Index)
		{
			if (UPackage* Package = FindPackage(nullptr, *TimedPackageName(Index)))
			{
				if (UDNA3Asset* Asset = FindObject<UDNA3Asset>(Package, TEXT("TimedLoad")))
				{
					Asset->ClearFlags(RF_Public | RF_Standalone);
					Asset->MarkAsGarbage();
				}
				ResetLoaders(Package);
			}
		}
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		for (int32 Index = 0; Index < NumAssets; ++Index)
		{
			IFileManager::Get().Delete(*TimedFilename(Index), false, false, true);
		}
	}

	// One asset's package loaded fresh: what its load to its image (the initialization is the load's), its first rig
	// and a cook's save of it take, and what the asset and the process hold behind each.
	struct FTimedLoad
	{
		FTimedLoad(FAutomationTestBase& Test, TConstArrayView<uint8> ImageBytes)
		{
			if (!SaveTimedPackages(Test, ImageBytes, 1))
			{
				return;
			}
			const uint64 PhysicalBefore = FPlatformMemory::GetStats().UsedPhysical;
			uint64 Start = FPlatformTime::Cycles64();
			UDNA3Asset* Asset = LoadTimedAsset(0);
			const TSharedPtr<const FDNA3Image> Image = Asset != nullptr ? Asset->GetImage() : nullptr;
			LoadMilliseconds = FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - Start);
			if (Asset != nullptr)
			{
				bImage = Image.IsValid();
				if (bImage)
				{
					NumImageBytesHeld = Image->GetBytes().Num();
					NumStoredBytesHeld = CountStoredBytesHeld(*Asset);
					NumPhysicalAtTheImage = FMath::Max<int64>(0, static_cast<int64>(FPlatformMemory::GetStats().UsedPhysical) - static_cast<int64>(PhysicalBefore));

					URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
					Start = FPlatformTime::Cycles64();
					bRig = WaitUntil([Rigs, Asset]() { return FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid(); });
					RigMilliseconds = FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - Start);
					EndFrames(*Asset, FPlatformTime::Seconds());
					if (const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset))
					{
						NumResidentBehindTheRig = static_cast<int64>(Residency->GetResidentSize());
					}
					NumPhysicalBehindTheRig = FMath::Max<int64>(0, static_cast<int64>(FPlatformMemory::GetStats().UsedPhysical) - static_cast<int64>(PhysicalBefore));

					TArray<uint8> Cooked;
					Start = FPlatformTime::Cycles64();
					bCooked = CookSave(*Asset, Cooked);
					CookSaveMilliseconds = FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - Start);
					NumCookedBytes = Cooked.Num();
				}
			}
			DropTimedPackages(Test, 1);
		}

		bool bImage = false;
		bool bRig = false;
		bool bCooked = false;
		double LoadMilliseconds = 0.0;
		double RigMilliseconds = 0.0;
		double CookSaveMilliseconds = 0.0;
		int64 NumImageBytesHeld = 0;
		int64 NumStoredBytesHeld = 0;
		int64 NumResidentBehindTheRig = 0;
		int64 NumPhysicalAtTheImage = 0;
		int64 NumPhysicalBehindTheRig = 0;
		int64 NumCookedBytes = 0;
	};

	// NumAssets packages loaded one behind another, as a level's assets are, each to its first image: the
	// milliseconds of the whole set; negative where one does not load or hands out no image.
	static double TimeASetsLoad(FAutomationTestBase& Test, TConstArrayView<uint8> ImageBytes, int32 NumAssets)
	{
		if (!SaveTimedPackages(Test, ImageBytes, NumAssets))
		{
			return -1.0;
		}
		bool bLoaded = true;
		const uint64 Start = FPlatformTime::Cycles64();
		for (int32 Index = 0; bLoaded && Index < NumAssets; ++Index)
		{
			const UDNA3Asset* Asset = LoadTimedAsset(Index);
			bLoaded = Asset != nullptr && Asset->GetImage().IsValid();
		}
		const double Milliseconds = FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - Start);
		DropTimedPackages(Test, NumAssets);
		return bLoaded ? Milliseconds : -1.0;
	}
}

// The load of an asset over the image of a file, five times from a fresh package per setup - as an editor
// hands out the whole image, and as it hands out a streamed one under a.RigLogic5.StreamInEditor - and,
// with RL5_TEST_LOAD_SET, of that many such assets one behind another, to their images.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3TimingAnAssetsLoadOfAnImageFile,
	"RigLogic5.DNA3.Timing.AnAssetsLoadIsTimedOnAnImageFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3TimingAnAssetsLoadOfAnImageFile::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FString File = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_LOAD_IMAGE"));
	TArray<uint8> ImageBytes;
	if (File.IsEmpty() || !FFileHelper::LoadFileToArray(ImageBytes, *File))
	{
		AddWarning(TEXT("skipped: RL5_TEST_LOAD_IMAGE names the file of a DNA3 image to store in an asset and load"));
		return true;
	}
	const int32 NumSet = FCString::Atoi(*FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_LOAD_SET")));
	const int32 NumRuns = 5;
	for (const bool bStreamed : {false, true})
	{
		TOptional<FStreamInEditor> AsAGame;
		if (bStreamed)
		{
			AsAGame.Emplace();
		}
		const TCHAR* Setup = bStreamed ? TEXT("streamed under the console variable") : TEXT("whole in an editor");
		TArray<double> Load;
		TArray<double> Rig;
		TArray<double> Cook;
		TArray<double> Set;
		for (int32 Run = 0; Run < NumRuns; ++Run)
		{
			const FTimedLoad Timed(*this, ImageBytes);
			if (!TestTrue(*FString::Printf(TEXT("%s, run %d: the asset loads, hands out its image, compiles its rig and saves for a cook"), Setup, Run), Timed.bImage && Timed.bRig && Timed.bCooked))
			{
				return false;
			}
			Load.Add(Timed.LoadMilliseconds);
			Rig.Add(Timed.RigMilliseconds);
			Cook.Add(Timed.CookSaveMilliseconds);
			if (NumSet > 0)
			{
				Set.Add(TimeASetsLoad(*this, ImageBytes, NumSet));
				if (!TestTrue(*FString::Printf(TEXT("%s, run %d: each asset of the set loads and hands out its image"), Setup, Run), Set.Last() >= 0.0))
				{
					return false;
				}
			}
			if (Run + 1 == NumRuns)
			{
				for (TArray<double>* Times : {&Load, &Rig, &Cook, &Set})
				{
					Times->Sort();
				}
				AddInfo(FString::Printf(TEXT("timing | %s | asset load | image bytes %d | load to its image ms %.3f | first rig ms %.3f | cook save ms %.3f | set of %d to their images ms %.3f | image bytes held %lld | stored bytes held %lld | resident behind the rig %lld | cooked state bytes %lld | physical at the image %lld | physical behind the rig %lld"),
					Setup, ImageBytes.Num(), Load[NumRuns / 2], Rig[NumRuns / 2], Cook[NumRuns / 2], NumSet, Set.IsEmpty() ? 0.0 : Set[NumRuns / 2],
					Timed.NumImageBytesHeld, Timed.NumStoredBytesHeld, Timed.NumResidentBehindTheRig, Timed.NumCookedBytes, Timed.NumPhysicalAtTheImage, Timed.NumPhysicalBehindTheRig));
			}
		}
	}
	return true;
}

// A streamed image's one locked image moves into the task at its launch and comes back at the frame's end that
// takes the task's result, on the game thread: in between the image answers no locked image, the task ended or
// not, and a second residency over the image makes no move - no fetch, no unload. The frame's end that takes the
// first use launches the task that unloads alone, which takes the locked image; behind that one's take the image answers
// a locked image again and the second residency moves.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheImageIsLockedFromTheLaunchToTheTake,
	"RigLogic5.RL5.Residency.TheImageAnswersNoLockedImageFromTheTasksLaunchToItsTake",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheImageIsLockedFromTheLaunchToTheTake::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid() && Asset->GetImage().IsValid()))
	{
		return false;
	}
	const TSharedRef<FDNA3Image> Image = Asset->GetImage().ToSharedRef();
	const double Now = FPlatformTime::Seconds();
	const TSharedPtr<FRL5Residency> First = FRL5Residency::Create(Image, FRL5Configuration(Asset->GetComposition(), nullptr), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("first"));
	const TSharedPtr<FRL5Residency> Second = FRL5Residency::Create(Image, FRL5Configuration(Asset->GetComposition(), nullptr), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("second"));
	First->KeepAlive(FRL5MeshLOD{0});
	// Issues the fetch and launches the task behind it, which the release's landing runs.
	First->Advance(Now, Now);
	const bool bLaunched = First->HasTaskInFlight() && !First->IsTaskComplete() && !Image->TryLock().IsValid();
	Held->Release([](int32) { return EStatus::Done; });
	Second->KeepAlive(FRL5MeshLOD{0});
	const bool bSecondMoved = Second->Advance(Now, Now);
	First->WaitForTask();
	const bool bLockedBehindTheEnd = First->IsTaskComplete() && !Image->TryLock().IsValid();
	const bool bSecondMovedBehindTheEnd = Second->Advance(Now, Now);
	TestTrue(TEXT("from the task's launch to its take the image answers no locked image, the task ended or not, and a second residency over it makes no move"),
		bLaunched && !bSecondMoved && bLockedBehindTheEnd && !bSecondMovedBehindTheEnd && !Second->HasTaskInFlight() && Held->NumFlushes == 1 && Held->NumHeld() == 0);
	// The frame's end that takes launches the task that unloads alone, which takes the locked image; the one behind it takes that task.
	First->Advance(Now, Now);
	const bool bUnloadLaunched = First->HasTaskInFlight() && !Image->TryLock().IsValid();
	First->WaitForTask();
	First->Advance(Now, Now);
	const bool bUnlocked = bUnloadLaunched && !First->HasTaskInFlight() && First->GetRig().Rig.IsValid() && Image->TryLock().IsValid();
	TestTrue(TEXT("behind the take of the task that unloads alone the image answers a locked image again, and the second residency moves: it fetches and launches its task"),
		bUnlocked && Second->Advance(Now, Now) && Second->HasTaskInFlight() && Held->NumFlushes == 2 && Held->NumHeld() > 0);
	// The second's fetch reads what the unload dropped: a held read left unlanded would hold the asset's collection, and the
	// second residency's end, for ever.
	Held->Release([](int32) { return EStatus::Done; });
	TestTrue(TEXT("its reads landed before the test returns, no fetch of the image is in flight"), !Image->HasFetchInFlight());
	return true;
}

// A locked image the caller holds of a streamed image is the image's one: a residency over it neither fetches nor
// unloads while it stands, and fetches behind its end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyWaitsForALockedImageTheCallerHolds,
	"RigLogic5.RL5.Residency.AResidencyMakesNoMoveWhileTheCallerHoldsTheLockedImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyWaitsForALockedImageTheCallerHolds::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid() && Asset->GetImage().IsValid()))
	{
		return false;
	}
	const TSharedRef<FDNA3Image> Image = Asset->GetImage().ToSharedRef();
	const double Now = FPlatformTime::Seconds();
	const TSharedPtr<FRL5Residency> Residency = FRL5Residency::Create(Image, FRL5Configuration(Asset->GetComposition(), nullptr), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("residency"));
	Residency->KeepAlive(FRL5MeshLOD{0});
	bool bMovedWhileLocked = true;
	bool bSecondLockedImage = true;
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image->TryLock();
		bSecondLockedImage = Image->TryLock().IsValid();
		bMovedWhileLocked = !LockedImage.IsValid() || Residency->Advance(Now, Now) || Residency->HasTaskInFlight() || Held->NumFlushes > 0 || Held->NumHeld() > 0;
	}
	TestTrue(TEXT("while the caller holds the locked image the image answers no second one and the residency makes no move"), !bSecondLockedImage && !bMovedWhileLocked);
	TestTrue(TEXT("behind its end the residency fetches and launches the task behind the fetch"), Residency->Advance(Now, Now) && Residency->HasTaskInFlight() && Held->NumHeld() > 0);
	// The residency's end hands its task, which the reads' landing runs, to the game thread.
	Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
	return true;
}

// A whole image answers any number of locked images at once, each over the one DNA, taken and ended on any thread:
// one on another thread while the game thread holds two.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ImageAWholeImageAnswersLockedImagesOnAnyThread,
	"RigLogic5.DNA3.Image.AWholeImageAnswersLockedImagesOnAnyThreadAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ImageAWholeImageAnswersLockedImagesOnAnyThread::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedFirst = Rig.Image->TryLock();
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedSecond = Rig.Image->TryLock();
	TestTrue(TEXT("both locked images of the whole image are held at once, over its one DNA"),
		!Rig.Image->IsStreamed() && LockedFirst.IsValid() && LockedSecond.IsValid() && &LockedFirst->GetDNA() == &LockedSecond->GetDNA());
	const dna3::DNA* const OnTheGameThread = LockedFirst.IsValid() ? &LockedFirst->GetDNA() : nullptr;
	const bool bOnAnotherThread = Async(EAsyncExecution::Thread, [&Rig, OnTheGameThread]()
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> OnAnotherThread = Rig.Image->TryLock();
		return OnAnotherThread.IsValid() && &OnAnotherThread->GetDNA() == OnTheGameThread;
	}).Get();
	TestTrue(TEXT("a third is taken and ended on another thread while the game thread holds both"), bOnAnotherThread && LockedFirst.IsValid() && LockedSecond.IsValid());
	return true;
}

namespace UE::RL5Module::StreamedAssetTests
{
	// DNA3's Required units, each ask counted.
	struct FCountedRequiredUnits final : n2io::ImageFilter
	{
		virtual bool isUnitNeeded(const n2io::UnitQuery& Unit, const n2io::FilterContext* Context) const override
		{
			++NumAsks;
			return Required.isUnitNeeded(Unit, Context);
		}

		virtual bool isUnitRangeNeeded(const n2io::UnitRangeQuery& Range, const n2io::FilterContext* Context) const override
		{
			++NumAsks;
			return Required.isUnitRangeNeeded(Range, Context);
		}

		virtual n2io::UnitKeyRange keyRange() const override
		{
			return Required.keyRange();
		}

		const n2io::UnitTypeFilter Required = dna3::filters::presets::required();
		mutable int32 NumAsks = 0;
	};

	// The image extension of DNA3's own rule: its Required units inline, nothing added at a cook.
	class FRequiredImageExtension final : public IDNA3ImageExtension
	{
	public:
		virtual const n2io::ImageFilter* GetInlineUnits() const override
		{
			return &InlineUnits;
		}

		virtual bool HoldsUnitType(n2io::UnitType) const override
		{
			return false;
		}

		virtual FDNA3CookedImage CookImage(const FDNA3Image&, n2io::PersistentId, const ITargetPlatform*) const override
		{
			return FDNA3CookedImage();
		}

		virtual FString GetCookKey(const ITargetPlatform*) const override
		{
			return FString();
		}

		FCountedRequiredUnits InlineUnits{};
	};

	// An image extension whose cook writes the source image's own bytes and counts its cooks. Its key is new to the
	// derived data cache at each construction, so no earlier run's value is a hit.
	class FCountedCookImageExtension final : public IDNA3ImageExtension
	{
	public:
		virtual const n2io::ImageFilter* GetInlineUnits() const override
		{
			return &InlineUnits;
		}

		virtual bool HoldsUnitType(n2io::UnitType) const override
		{
			return false;
		}

		virtual FDNA3CookedImage CookImage(const FDNA3Image& SourceImage, n2io::PersistentId, const ITargetPlatform*) const override
		{
			++NumCookBuilds;
			FDNA3CookedImage Cooked;
			Cooked.Status = EDNA3CookStatus::Cooked;
			Cooked.Bytes = TArray<uint8>(SourceImage.GetBytes());
			return Cooked;
		}

		virtual FString GetCookKey(const ITargetPlatform*) const override
		{
			return Key;
		}

		FCountedRequiredUnits InlineUnits{};
		FString Key = FGuid::NewGuid().ToString();
		mutable int32 NumCookBuilds = 0;
	};

	// Extension is the registered image extension while it stands; the one registered before stands again behind it.
	class FRegisteredImageExtension
	{
	public:
		explicit FRegisteredImageExtension(const IDNA3ImageExtension* InExtension)
			: Standing(FDNA3Module::Get().GetImageExtension())
			, Extension(InExtension)
		{
			FDNA3Module::Get().UnregisterImageExtension(Standing);
			FDNA3Module::Get().RegisterImageExtension(Extension);
		}

		~FRegisteredImageExtension()
		{
			FDNA3Module::Get().UnregisterImageExtension(Extension);
			FDNA3Module::Get().RegisterImageExtension(Standing);
		}

	private:
		const IDNA3ImageExtension* const Standing;
		const IDNA3ImageExtension* const Extension;
	};

	// The bytes the cooked layout of Asset for Target reads back as; empty where its PreSave made none.
	static TArray<uint8> CookedBytesOf(const UDNA3Asset& Asset, const ITargetPlatform* Target)
	{
		const TSharedPtr<const FDNA3ImageBulkData> Layout = FDNA3AssetTestSeam::GetCookedLayout(Asset, Target);
		TOptional<TArray<uint8>> Bytes = Layout.IsValid() ? FDNA3AssetTestSeam::ReadWhole(Layout.ToSharedRef()) : TOptional<TArray<uint8>>();
		return Bytes.IsSet() ? MoveTemp(*Bytes) : TArray<uint8>();
	}

	// Object's PreSave for a cook for Target, its derived data cache's puts landed behind it.
	static void CookThroughTheCache(UObject& Object, const ITargetPlatform* Target)
	{
		PreSaveForCook(Object, Target);
		UE::DerivedData::GetCache().WaitForIdle();
	}

	static FDNA3Module& GetDNA3Module()
	{
		return FDNA3Module::Get();
	}

	// RigLogic 5's image extension, its cooks counted in NumCookBuilds and its key new to the derived data cache at each
	// construction; where Dumped is set, a cook dumps under it in place of the configuration the extension asks. Its mesh
	// data inputs read are counted in NumMeshDataReads, its mesh data builds in NumMeshDataBuilds and its checks of mesh
	// data in NumMeshDataGates, under a key whose MeshDataKey is new at each construction; where bTruncatesMeshData, a
	// build hands back the record less its last byte.
	class FCountedRL5ImageExtension final : public IDNA3ImageExtension
	{
	public:
		FCountedRL5ImageExtension(int32& InNumCookBuilds, int32& InNumMeshDataReads, int32& InNumMeshDataBuilds, int32& InNumMeshDataGates)
			: NumCookBuilds(InNumCookBuilds)
			, NumMeshDataReads(InNumMeshDataReads)
			, NumMeshDataBuilds(InNumMeshDataBuilds)
			, NumMeshDataGates(InNumMeshDataGates)
		{
		}

		virtual const n2io::ImageFilter* GetInlineUnits() const override
		{
			return Standing.GetInlineUnits();
		}

		virtual bool HoldsUnitType(n2io::UnitType Type) const override
		{
			return Standing.HoldsUnitType(Type);
		}

		virtual void OnImageReplaced(const UDNA3Asset& Asset) const override
		{
			Standing.OnImageReplaced(Asset);
		}

		virtual FDNA3CookedImage CookImage(const FDNA3Image& SourceImage, n2io::PersistentId Composition, const ITargetPlatform* Target) const override
		{
			++NumCookBuilds;
			return Dumped.IsSet() ? FRL5RigLogic::DumpCompiledUnits(SourceImage.GetBytes(), Dumped.GetValue(), FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch))
				: Standing.CookImage(SourceImage, Composition, Target);
		}

		virtual FString ValidateCookedImage(const FDNA3Image& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const override
		{
			return Standing.ValidateCookedImage(Cooked, Composition, Target);
		}

		virtual TUniquePtr<const n2io::ImageFilter> MakeCompiledRigUnits(const FDNA3LockedImage& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const override
		{
			return Standing.MakeCompiledRigUnits(Cooked, Composition, Target);
		}

		virtual FString GetCookKey(const ITargetPlatform*) const override
		{
			return Key;
		}

		virtual TUniquePtr<const IDNA3MeshDataInputs> ReadMeshDataInputs(const USkeletalMesh& Mesh, const UDNA3Asset& Asset) const override
		{
			++NumMeshDataReads;
			return Standing.ReadMeshDataInputs(Mesh, Asset);
		}

		virtual TArray<uint8> CookMeshData(const IDNA3MeshDataInputs& Inputs) const override
		{
			++NumMeshDataBuilds;
			TArray<uint8> Built = Standing.CookMeshData(Inputs);
			if (bTruncatesMeshData && !Built.IsEmpty())
			{
				Built.SetNum(Built.Num() - 1);
			}
			return Built;
		}

		virtual FString GetMeshDataCookKey(const IDNA3MeshDataInputs& Inputs) const override
		{
			const FString Text = Standing.GetMeshDataCookKey(Inputs);
			return Text.IsEmpty() ? Text : Text + TEXT(" Test=") + MeshDataKey;
		}

		virtual FString ValidateCookedMeshData(TConstArrayView<uint8> Cooked, const IDNA3MeshDataInputs& Inputs) const override
		{
			++NumMeshDataGates;
			return Standing.ValidateCookedMeshData(Cooked, Inputs);
		}

		const FRL5ImageExtension Standing;
		TOptional<FRL5Configuration> Dumped;
		const FString Key = FGuid::NewGuid().ToString();
		int32& NumCookBuilds;
		FString MeshDataKey = FGuid::NewGuid().ToString();
		int32& NumMeshDataReads;
		int32& NumMeshDataBuilds;
		int32& NumMeshDataGates;
		bool bTruncatesMeshData = false;
	};

	// An asset of Rig cooked for the running platform under an FCountedRL5ImageExtension, its joints layout Layout, its
	// floating point type Float; the LogDNA3 lines holding Reported are counted across Cook. Other is Asked in half floats,
	// whose Joints and ML units a restore under Asked takes widened.
	class FStatedCook final : public FOutputDevice
	{
	public:
		explicit FStatedCook(const FAuthoredRig& InRig, ERL5CookedJointsLayout Layout = ERL5CookedJointsLayout::FollowTheCookingMachine)
			: Rig(InRig)
			, Running(GetRunningTargetPlatform())
			, Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient))
			, LayoutWas(GetMutableDefault<URL5Settings>()->JointsLayout)
			, TypeWas(GetMutableDefault<URL5Settings>()->FloatingPointType)
			, Extension(NumCookBuilds, NumMeshDataReads, NumMeshDataBuilds, NumMeshDataGates)
		{
			URL5Settings* Settings = GetMutableDefault<URL5Settings>();
			Settings->JointsLayout = FPerPlatformRL5JointsLayout();
			Settings->JointsLayout.Default = static_cast<int32>(Layout);
			Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
			Settings->FloatingPointType.Default = static_cast<int32>(ERL5CookedFloatingPointType::Float);
			bTaken = Rig.Image.IsValid() && Running != nullptr && Asset->Import(Rig.Image.ToSharedRef());
			Asked = Extension.Standing.GetDumpConfiguration(Asset->GetComposition(), Running);
			Other = Asked;
			Other.FloatingPointType = ERL5FloatingPointType::HalfFloat;
		}

		virtual ~FStatedCook() override
		{
			GetMutableDefault<URL5Settings>()->JointsLayout = LayoutWas;
			GetMutableDefault<URL5Settings>()->FloatingPointType = TypeWas;
			Asset->MarkAsGarbage();
		}

		TArray<uint8> DumpUnder(const FRL5Configuration& Configuration) const
		{
			return bTaken ? FRL5RigLogic::DumpCompiledUnits(Rig.Image->GetBytes(), Configuration, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch)).Bytes : TArray<uint8>();
		}

		// The library's Check of Bytes under the configuration the cook states; unset where they do not load.
		TOptional<rl5::Result> CheckUnderAsked(const TArray<uint8>& Bytes, rl5::CompiledUnitCheck Check) const
		{
			const TSharedPtr<FDNA3Image> Loaded = Bytes.IsEmpty() ? nullptr : FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes)).Image;
			return Loaded.IsValid() ? TOptional<rl5::Result>(UE::RL5Module::Private::ValidateCompiledUnits(Loaded->TryLock(), Asked, Check)) : TOptional<rl5::Result>();
		}

		// Bytes held by the derived data cache under the cook's key.
		void Store(const TArray<uint8>& Bytes) const
		{
			using namespace UE::DerivedData;
			const FRegisteredImageExtension Registered(&Extension);
			const FString Key = FDNA3AssetTestSeam::GetCookKey(FDNA3AssetTestSeam::GetCookKeyInputs(*Asset, Running));
			FRequestOwner Blocking(EPriority::Blocking);
			GetCache().PutValue({FCachePutValueRequest{UE::FSharedString(TEXT("RL5StreamedAssetTest")), ConvertLegacyCacheKey(Key),
				FValue::Compress(FSharedBuffer::MakeView(Bytes.GetData(), Bytes.Num())), ECachePolicy::Store}}, Blocking);
			Blocking.Wait();
		}

		// The bytes of the cooked layout.
		TArray<uint8> Cook()
		{
			const FRegisteredImageExtension Registered(&Extension);
			GLog->AddOutputDevice(this);
			CookThroughTheCache(*Asset, Running);
			GLog->RemoveOutputDevice(this);
			return CookedBytesOf(*Asset, Running);
		}

		virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (Category == FName(TEXT("LogDNA3")) && !Reported.IsEmpty() && FCString::Strstr(Text, *Reported) != nullptr)
			{
				++NumReported;
			}
		}

		// A line arrives on the thread that logs it, before the logging call returns: the game thread, for every line holding
		// Reported. A device that answers false gets it from the log's own thread, maybe behind its removal: uncounted.
		virtual bool CanBeUsedOnMultipleThreads() const override
		{
			return true;
		}

		const FAuthoredRig& Rig;
		FString Reported;
		const ITargetPlatform* const Running;
		UDNA3Asset* const Asset;
		const FPerPlatformRL5JointsLayout LayoutWas;
		const FPerPlatformRL5FloatingPointType TypeWas;
		int32 NumCookBuilds = 0;
		int32 NumMeshDataReads = 0;
		int32 NumMeshDataBuilds = 0;
		int32 NumMeshDataGates = 0;
		FCountedRL5ImageExtension Extension;
		FRL5Configuration Asked;
		FRL5Configuration Other;
		bool bTaken = false;
		int32 NumReported = 0;
	};

	// The cook's words of an image the Restore check under its own configuration passes with Restored.data modules adapted.
	static FString AdaptedRefusalOf(const rl5::Result& Restored)
	{
		return FString::Printf(TEXT("the Restore check takes %llu module(s) adapted under the cook's own configuration"), static_cast<uint64>(Restored.data));
	}

	// A cooked image the derived data cache holds under Cook's key, dumped under Laid, which the Metadata check accepts and
	// the Restore check under the cook's own configuration passes with modules adapted: the cook refuses it in one line at
	// Log naming them, and builds it again from the source image once, storing the dump this machine makes under the
	// asked configuration, which that check passes with no module adapted.
	static bool TestCachedImageRefusedAdapted(FAutomationTestBase& Test, FStatedCook& Cook, const FRL5Configuration& Laid)
	{
		const TArray<uint8> Stale = Cook.DumpUnder(Laid);
		const TArray<uint8> Fresh = Cook.DumpUnder(Cook.Asked);
		const TOptional<rl5::Result> StaleMetadata = Cook.CheckUnderAsked(Stale, rl5::CompiledUnitCheck::Metadata);
		const TOptional<rl5::Result> StaleRestore = Cook.CheckUnderAsked(Stale, rl5::CompiledUnitCheck::Restore);
		const TOptional<rl5::Result> FreshRestore = Cook.CheckUnderAsked(Fresh, rl5::CompiledUnitCheck::Restore);
		if (!Test.TestTrue(TEXT("the asset takes the authored image, and the two dumps load and differ"), Cook.bTaken && StaleRestore.IsSet() && FreshRestore.IsSet() && Stale != Fresh))
		{
			return false;
		}
		Test.TestTrue(TEXT("the Metadata check accepts the cached image"), StaleMetadata.IsSet() && StaleMetadata->status == rl5::Status::Ok);
		Test.TestTrue(*FString::Printf(TEXT("the Restore check under the cook's own configuration passes the cached image with %llu module(s) adapted and the fresh dump with %llu"),
			static_cast<uint64>(StaleRestore->data), static_cast<uint64>(FreshRestore->data)),
			StaleRestore->status == rl5::Status::Ok && StaleRestore->data > 0u && FreshRestore->status == rl5::Status::Ok && FreshRestore->data == 0u);
		Cook.Reported = TEXT("the derived data cache holds is refused: ") + AdaptedRefusalOf(StaleRestore.GetValue()) + TEXT(": it is cooked again");
		Cook.Store(Stale);
		const TArray<uint8> Cooked = Cook.Cook();
		Test.TestTrue(TEXT("the cached image is refused in one line naming its adapted modules"), Cook.NumReported == 1);
		Test.TestTrue(TEXT("one build, its bytes the dump under the asked configuration"), Cook.NumCookBuilds == 1 && HoldSameBytes(Cooked, Fresh));
		return true;
	}

	// The DNA3 user data of Fixture's mesh, cooked through the derived data cache under an FCountedRL5ImageExtension
	// registered across each PreSave; the LogDNA3 lines holding Reported counted across them. Take reads the user data once
	// Fixture holds a mesh carrying an asset.
	class FMeshDataCook final : public FOutputDevice
	{
	public:
		explicit FMeshDataCook(const TCHAR* InReported)
			: Reported(InReported)
			, Running(GetRunningTargetPlatform())
			, Extension(NumCookBuilds, NumMeshDataReads, NumMeshDataBuilds, NumMeshDataGates)
		{
		}

		bool Take()
		{
			UserData = Fixture.Mesh.IsValid() ? Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>() : nullptr;
			return UserData != nullptr && UserData->DNA3Asset != nullptr && Running != nullptr;
		}

		// The key the user data's PreSave asks the derived data cache under, its inputs read by the standing extension: no
		// read counted.
		FString CacheKey() const
		{
			const TUniquePtr<const IDNA3MeshDataInputs> Inputs = Extension.Standing.ReadMeshDataInputs(*Fixture.Mesh, *Fixture.Asset);
			return FDNA3AssetTestSeam::GetCookKey({TEXT("MeshData=") + (Inputs.IsValid() ? Extension.GetMeshDataCookKey(*Inputs) : FString())});
		}

		// Bytes held by the derived data cache under CacheKey.
		void Store(TConstArrayView<uint8> Bytes) const
		{
			using namespace UE::DerivedData;
			FRequestOwner Blocking(EPriority::Blocking);
			GetCache().PutValue({FCachePutValueRequest{UE::FSharedString(TEXT("RL5StreamedAssetTest")), ConvertLegacyCacheKey(CacheKey()),
				FValue::Compress(FSharedBuffer::MakeView(Bytes.GetData(), Bytes.Num())), ECachePolicy::Store}}, Blocking);
			Blocking.Wait();
		}

		// Whether the derived data cache holds a value under CacheKey.
		bool IsHeld() const
		{
			using namespace UE::DerivedData;
			bool bHeld = false;
			FRequestOwner Blocking(EPriority::Blocking);
			GetCache().GetValue({FCacheGetValueRequest{UE::FSharedString(TEXT("RL5StreamedAssetTest")), ConvertLegacyCacheKey(CacheKey())}}, Blocking, [&bHeld](FCacheGetValueResponse&& Response)
			{
				bHeld = Response.Status == EStatus::Ok;
			});
			Blocking.Wait();
			return bHeld;
		}

		// A cook's PreSave for Target, the puts landed behind it.
		void PreSave(const ITargetPlatform* Target)
		{
			const FRegisteredImageExtension Registered(&Extension);
			GLog->AddOutputDevice(this);
			CookThroughTheCache(*UserData, Target);
			GLog->RemoveOutputDevice(this);
		}

		// The record Target's save writes, empty for none; unset where its cooked load does not read it whole.
		TOptional<TArray<uint8>> Saved(const ITargetPlatform* Target)
		{
			TArray<uint8> Bytes;
			const TOptional<TSharedPtr<const TArray<uint8>>> Carried = CookSerialize(*UserData, Bytes, Target) ? CookedMeshDataLoadedFrom(Bytes, Fixture.Mesh.Get())
				: TOptional<TSharedPtr<const TArray<uint8>>>();
			if (!Carried.IsSet())
			{
				return TOptional<TArray<uint8>>();
			}
			return TOptional<TArray<uint8>>(Carried.GetValue().IsValid() ? *Carried.GetValue() : TArray<uint8>());
		}

		// A cook for the running target, PreSave then save, its prepared record released behind it: the next cook asks the
		// derived data cache.
		TOptional<TArray<uint8>> Cook()
		{
			PreSave(Running);
			TOptional<TArray<uint8>> Record = Saved(Running);
			UserData->ClearAllCachedCookedPlatformData();
			return Record;
		}

		virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (Category == FName(TEXT("LogDNA3")) && FCString::Strstr(Text, Reported) != nullptr)
			{
				++NumReported;
			}
		}

		virtual bool CanBeUsedOnMultipleThreads() const override
		{
			return true;
		}

		FAnimNodeFixture Fixture;
		const TCHAR* const Reported;
		const ITargetPlatform* const Running;
		int32 NumCookBuilds = 0;
		int32 NumMeshDataReads = 0;
		int32 NumMeshDataBuilds = 0;
		int32 NumMeshDataGates = 0;
		FCountedRL5ImageExtension Extension;
		UDNA3AssetUserData* UserData = nullptr;
		int32 NumReported = 0;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ModuleRegistersOneImageExtension,
	"RigLogic5.DNA3.Module.TheImageExtensionIsRigLogic5sASecondIsRefusedAndNoneOnceUnregistered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ModuleRegistersOneImageExtension::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	FDNA3Module& Module = GetDNA3Module();
	const IDNA3ImageExtension* const Standing = Module.GetImageExtension();
	if (!TestNotNull(TEXT("RigLogic 5's module registers its image extension at startup"), Standing))
	{
		return false;
	}
	const FRequiredImageExtension Extension;
	ExpectEnsure(*this, TEXT("Extension != nullptr && ImageExtension == nullptr"), TEXT("an image extension is refused"));
	Module.RegisterImageExtension(&Extension);
	const bool bSecondRefused = Module.GetImageExtension() == Standing;
	Module.UnregisterImageExtension(&Extension);
	const bool bOtherIgnored = Module.GetImageExtension() == Standing;
	Module.UnregisterImageExtension(Standing);
	const bool bNoneOnceUnregistered = Module.GetImageExtension() == nullptr;
	Module.RegisterImageExtension(Standing);
	TestTrue(TEXT("a second registration is refused, the first standing; another pointer unregistered changes nothing; none once the registered one is unregistered"),
		bSecondRefused && bOtherIgnored && bNoneOnceUnregistered && Module.GetImageExtension() == Standing);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetALoadUnderAnExtensionOfDNA3sRuleLeavesTheUnitsItLeavesWithout,
	"RigLogic5.DNA3.Asset.ALoadUnderAnImageExtensionHandingDNA3sRuleLeavesTheSameUnitsReady",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetALoadUnderAnExtensionOfDNA3sRuleLeavesTheUnitsItLeavesWithout::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FStreamInEditor AsAGame;
	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	if (Bytes.IsEmpty() || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable))
	{
		return false;
	}
	FStreamedAsset Without;
	if (!Without.Store(*this, TEXT("ExtensionNone"), Bytes))
	{
		return false;
	}
	// Registered across the import, the save and the load alone, then what stood before is registered again.
	FDNA3Module& Module = GetDNA3Module();
	const IDNA3ImageExtension* const Standing = Module.GetImageExtension();
	const FRequiredImageExtension Extension;
	FStreamedAsset With;
	Module.UnregisterImageExtension(Standing);
	Module.RegisterImageExtension(&Extension);
	const bool bLoaded = With.Store(*this, TEXT("ExtensionHanded"), Bytes);
	Module.UnregisterImageExtension(&Extension);
	Module.RegisterImageExtension(Standing);
	if (!bLoaded)
	{
		return false;
	}
	const TSharedPtr<const FDNA3Image> WithoutImage = Without.Asset->GetImage();
	const TSharedPtr<const FDNA3Image> WithImage = With.Asset->GetImage();
	if (!TestTrue(TEXT("both assets hand out a streamed image"), WithoutImage.IsValid() && WithoutImage->IsStreamed() && WithImage.IsValid() && WithImage->IsStreamed()))
	{
		return false;
	}
	TestTrue(TEXT("the load asks the inline units the extension hands"), Extension.InlineUnits.NumAsks > 0);
	const TArray<FUnitState> WithoutUnits = UnitsOf(WithoutImage->TryLock());
	const TArray<FUnitState> WithUnits = UnitsOf(WithImage->TryLock());
	TestTrue(TEXT("the units Ready behind the load are the ones the load under the standing extension leaves, every other unit as absent"),
		NumWithStatus(WithoutUnits, n2io::UnitStatus::Ready) > 0 && WithUnits == WithoutUnits);
	return true;
}

// The first cook of an asset builds its cooked image and puts it in the derived data cache; a second cook of the
// unchanged asset for the same target takes it from there, the same bytes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookASecondCookBuildsNothing,
	"RigLogic5.DNA3.Cook.ASecondCookOfAnUnchangedAssetBuildsNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookASecondCookBuildsNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("an asset takes the authored image"), Rig.Image.IsValid() && Asset->Import(Rig.Image.ToSharedRef())))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	const ITargetPlatform* const Running = GetRunningTargetPlatform();
	const FCountedCookImageExtension Extension;
	TArray<uint8> First;
	TArray<uint8> Second;
	{
		const FRegisteredImageExtension Registered(&Extension);
		CookThroughTheCache(*Asset, Running);
		First = CookedBytesOf(*Asset, Running);
		CookThroughTheCache(*Asset, Running);
		Second = CookedBytesOf(*Asset, Running);
	}
	TestTrue(TEXT("one build across two cooks, both cooked layouts the built bytes"),
		Extension.NumCookBuilds == 1 && First.Num() > 0 && HoldSameBytes(First, Second) && HoldSameBytes(First, Rig.Image->GetBytes()));
	Asset->MarkAsGarbage();
	return true;
}

// The cache key's inputs are named, in their order; each changed alone gives a key of its own, so a cook behind it
// builds again: shown by cooking for the inputs a test changes, the image extension's key and the source image.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookEachInputOfTheKeyBuildsAgain,
	"RigLogic5.DNA3.Cook.EachInputOfTheKeyBuildsAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookEachInputOfTheKeyBuildsAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	const FAuthoredRig Other = AuthorRig(*this, 3u);
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("an asset takes the authored image"), Rig.Image.IsValid() && Other.Image.IsValid() && Asset->Import(Rig.Image.ToSharedRef())))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	const ITargetPlatform* const Running = GetRunningTargetPlatform();
	FCountedCookImageExtension Extension;
	const FRegisteredImageExtension Registered(&Extension);
	const TArray<FString> Inputs = FDNA3AssetTestSeam::GetCookKeyInputs(*Asset, Running);
	const TArray<FString> Names = {TEXT("Source"), TEXT("Composition"), TEXT("Platform"), TEXT("N2IO"), TEXT("DNA3"), TEXT("Declarations"), TEXT("Extension")};
	bool bNamed = Inputs.Num() == Names.Num();
	TSet<FString> Keys = {FDNA3AssetTestSeam::GetCookKey(Inputs)};
	for (int32 Input = 0; bNamed && Input < Inputs.Num(); ++Input)
	{
		bNamed = Inputs[Input].StartsWith(Names[Input] + TEXT("="), ESearchCase::CaseSensitive);
		TArray<FString> Changed = Inputs;
		Changed[Input] += TEXT("changed");
		Keys.Add(FDNA3AssetTestSeam::GetCookKey(Changed));
	}
	TestTrue(TEXT("the inputs are Source, Composition, Platform, N2IO, DNA3, Declarations, Extension, in that order"), bNamed);
	TestTrue(TEXT("each input changed alone gives a key of its own"), Keys.Num() == Inputs.Num() + 1);
	CookThroughTheCache(*Asset, Running);
	const int32 AtTheFirstCook = Extension.NumCookBuilds;
	Extension.Key += TEXT("changed");
	CookThroughTheCache(*Asset, Running);
	const int32 BehindTheExtensionsKey = Extension.NumCookBuilds;
	const bool bTaken = Asset->Import(Other.Image.ToSharedRef());
	CookThroughTheCache(*Asset, Running);
	TestTrue(TEXT("a build at the first cook, again behind a changed extension key, again behind a changed source image"),
		AtTheFirstCook == 1 && BehindTheExtensionsKey == 2 && bTaken && Extension.NumCookBuilds == 3
		&& HoldSameBytes(CookedBytesOf(*Asset, Running), Other.Image->GetBytes()));
	Asset->MarkAsGarbage();
	return true;
}

// A value the derived data cache holds under the cook's key that the gates refuse is no hit: the image is built
// again, reported in one line at Log, and the value put in its place is the one the next cook takes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookARefusedCachedValueIsBuiltAgain,
	"RigLogic5.DNA3.Cook.ACachedValueThatFailsItsGateIsBuiltAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookARefusedCachedValueIsBuiltAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("an asset takes the authored image"), Rig.Image.IsValid() && Asset->Import(Rig.Image.ToSharedRef())))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	const ITargetPlatform* const Running = GetRunningTargetPlatform();
	const FCountedCookImageExtension Extension;
	TArray<uint8> Rebuilt;
	int32 AtTheRebuild = 0;
	TArray<ELogVerbosity::Type> Refusals;
	{
		const FRegisteredImageExtension Registered(&Extension);
		const FString Key = FDNA3AssetTestSeam::GetCookKey(FDNA3AssetTestSeam::GetCookKeyInputs(*Asset, Running));
		TArray<uint8> NotAnImage;
		NotAnImage.Init(0xCD, 256);
		{
			using namespace UE::DerivedData;
			FRequestOwner Blocking(EPriority::Blocking);
			GetCache().PutValue({FCachePutValueRequest{UE::FSharedString(TEXT("RL5StreamedAssetTest")), ConvertLegacyCacheKey(Key),
				FValue::Compress(FSharedBuffer::MakeView(NotAnImage.GetData(), NotAnImage.Num())), ECachePolicy::Store}}, Blocking);
			Blocking.Wait();
		}
		{
			const FLoggedLines Refused(TEXT("the derived data cache holds is refused"), LogDNA3);
			CookThroughTheCache(*Asset, Running);
			Refusals = Refused.Verbosities;
		}
		AtTheRebuild = Extension.NumCookBuilds;
		Rebuilt = CookedBytesOf(*Asset, Running);
		CookThroughTheCache(*Asset, Running);
	}
	TestTrue(TEXT("the refused value is built again, the built bytes are cooked, and the next cook takes them from the cache"),
		AtTheRebuild == 1 && Extension.NumCookBuilds == 1 && HoldSameBytes(Rebuilt, Rig.Image->GetBytes()));
	TestTrue(TEXT("the refused value is reported in one line, at Log"), Refusals.Num() == 1 && Refusals[0] == ELogVerbosity::Log);
	Asset->MarkAsGarbage();
	return true;
}

// An archive neither persistent nor transacting - a copy of the asset's properties - neither writes nor reads the
// image's part: the round trip leaves the very image the asset handed out, and neither archive in error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetANonPersistentArchiveKeepsTheImage,
	"RigLogic5.DNA3.Asset.AnArchiveNeitherPersistentNorTransactingKeepsTheImage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetANonPersistentArchiveKeepsTheImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<uint8> Bytes = AuthorLODImageBytes(*this, 3u);
	const TSharedPtr<FDNA3Image> Image = Bytes.IsEmpty() ? nullptr : ImportImage(*this, TArray<uint8>(Bytes));
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("the asset takes the image"), Image.IsValid() && Asset->Import(Image.ToSharedRef())))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	TArray<uint8> Record;
	bool bWriterInError = true;
	{
		FMemoryWriter Writer(Record, false);
		FObjectAndNameAsStringProxyArchive Saving(Writer, false);
		Asset->Serialize(Saving);
		bWriterInError = Saving.IsError();
	}
	bool bReaderInError = true;
	{
		FMemoryReader Reader(Record, false);
		Reader.SetCustomVersions(FCurrentCustomVersions::GetAll());
		FObjectAndNameAsStringProxyArchive Loading(Reader, false);
		Asset->Serialize(Loading);
		bReaderInError = Loading.IsError();
	}
	TestTrue(TEXT("neither archive is in error, and the asset hands out the very image it held, whole"),
		!bWriterInError && !bReaderInError && Asset->GetImage() == Image && HoldsOneWholeImage(*Asset, Bytes));
	Asset->MarkAsGarbage();
	return true;
}

// A cooked image the derived data cache holds under the cook's key, every gate of the bytes passed, whose compiled units
// the Metadata check refuses (the dump under a GUI mapping the cook does not name): the cook builds it again, says so
// in one line at Log, and stores the dump under the asked configuration; the asset's own image is unchanged.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACachedImageWhoseCompiledUnitsAreRefusedIsBuiltAgain,
	"RigLogic5.DNA3.Cook.ACachedImageWhoseCompiledUnitsTheMetadataCheckRefusesIsBuiltAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACachedImageWhoseCompiledUnitsAreRefusedIsBuiltAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	n2io::PersistentId GUIMapping;
	const FAuthoredRig Rig = AuthorRig(*this, 2u, [&GUIMapping](dna3::Fragment& Fragment) { GUIMapping = AuthorGUIMapping(Fragment); });
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const ITargetPlatform* const Running = GetRunningTargetPlatform();
	if (!TestTrue(TEXT("an asset takes the authored image"), Rig.Image.IsValid() && Running != nullptr && Asset->Import(Rig.Image.ToSharedRef())))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	Settings->JointsLayout = FPerPlatformRL5JointsLayout();
	Settings->JointsLayout.Default = static_cast<int32>(ERL5CookedJointsLayout::FollowTheCookingMachine);
	pma::MemoryResource* const Scratch = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const FRL5ImageExtension Extension;
	const FRL5Configuration Asked = Extension.GetDumpConfiguration(Asset->GetComposition(), Running);
	FRL5Configuration Other = Asked;
	Other.GUIMapping = GUIMapping;
	const TArray<uint8> Stale = FRL5RigLogic::DumpCompiledUnits(Rig.Image->GetBytes(), Other, Scratch).Bytes;
	const TArray<uint8> Fresh = FRL5RigLogic::DumpCompiledUnits(Rig.Image->GetBytes(), Asked, Scratch).Bytes;
	const FString Key = FDNA3AssetTestSeam::GetCookKey(FDNA3AssetTestSeam::GetCookKeyInputs(*Asset, Running));
	{
		using namespace UE::DerivedData;
		FRequestOwner Blocking(EPriority::Blocking);
		GetCache().PutValue({FCachePutValueRequest{UE::FSharedString(TEXT("RL5StreamedAssetTest")), ConvertLegacyCacheKey(Key),
			FValue::Compress(FSharedBuffer::MakeView(Stale.GetData(), Stale.Num())), ECachePolicy::Store}}, Blocking);
		Blocking.Wait();
	}
	int32 NumRefusals = 0;
	{
		const FLoggedLines Refused(TEXT("the derived data cache holds is refused: the Restore check refused"), LogDNA3);
		CookThroughTheCache(*Asset, Running);
		NumRefusals = Refused.Lines.Num();
	}
	const TArray<uint8> Cooked = CookedBytesOf(*Asset, Running);
	Settings->JointsLayout = LayoutWas;
	TestTrue(TEXT("the two dumps differ: the cached one is of another GUI mapping"), !Stale.IsEmpty() && !Fresh.IsEmpty() && Stale != Fresh);
	TestTrue(TEXT("the cached image is refused in one line naming the Restore check, which runs the Metadata check first"), NumRefusals == 1);
	TestTrue(TEXT("the cook stores the dump under the asked configuration, not the cached one"), HoldSameBytes(Cooked, Fresh));
	TestTrue(TEXT("the asset's own image is unchanged"), Asset->GetImage().IsValid() && HoldSameBytes(Asset->GetImage()->GetBytes(), Rig.Image->GetBytes()));
	Asset->MarkAsGarbage();
	return true;
}

// A cooked image the derived data cache holds under the key of a cook in Float, dumped in half floats, which the
// Metadata check accepts and the Restore check under the cook's own configuration passes with its modules widened: the
// cook refuses it in one line at Log naming the adapted modules, and builds it again from the source image once,
// storing the dump this machine makes under the asked configuration, which that check passes with no module adapted.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACachedImageOfTheOtherFloatingPointTypeIsBuiltAgainOnce,
	"RigLogic5.DNA3.Cook.ACachedImageOfTheOtherFloatingPointTypeIsBuiltAgainFromSourceOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACachedImageOfTheOtherFloatingPointTypeIsBuiltAgainOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	FStatedCook Cook(Rig);
	return TestCachedImageRefusedAdapted(*this, Cook, Cook.Other);
}

// The same of a cooked image laid in 16 rows under the key of a cook that states 8 rows, its Joints laid again under
// the cook's own configuration. Not run where the cook's 8 rows are not SSE's or this machine runs no AVX, which lays
// 16 rows.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACachedImageOfAnotherJointsLayoutIsBuiltAgainOnce,
	"RigLogic5.DNA3.Cook.ACachedImageLaidInSixteenRowsUnderACookInEightRowsIsBuiltAgainFromSourceOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACachedImageOfAnotherJointsLayoutIsBuiltAgainOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	FStatedCook Cook(Rig, ERL5CookedJointsLayout::EightRows);
	FRL5Configuration InSixteenRows = Cook.Asked;
	InSixteenRows.InstructionSet = ERL5InstructionSet::AVX;
	if (Cook.Asked.Resolved().InstructionSet != ERL5InstructionSet::SSE || InSixteenRows.Resolved().InstructionSet != ERL5InstructionSet::AVX)
	{
		AddInfo(TEXT("the cook's 8 rows are not SSE's on this machine, or it does not run AVX: the case is not run"));
		return true;
	}
	return TestCachedImageRefusedAdapted(*this, Cook, InSixteenRows);
}

// A cooked image the derived data cache holds under the cook's key, dumped under the asked configuration, is taken as
// before: no build, no refusal.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACachedImageOfTheStatedFloatingPointTypeIsTaken,
	"RigLogic5.DNA3.Cook.ACachedImageOfTheFloatingPointTypeTheCookStatesIsTaken",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACachedImageOfTheStatedFloatingPointTypeIsTaken::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	FStatedCook Cook(Rig);
	Cook.Reported = TEXT("the derived data cache holds is refused");
	const TArray<uint8> Fresh = Cook.DumpUnder(Cook.Asked);
	if (!TestTrue(TEXT("the asset takes the authored image, and it is dumped"), Cook.bTaken && !Fresh.IsEmpty()))
	{
		return false;
	}
	Cook.Store(Fresh);
	const TArray<uint8> Cooked = Cook.Cook();
	TestTrue(TEXT("no build and no refusal: the cooked layout is the cached image"), Cook.NumCookBuilds == 0 && Cook.NumReported == 0 && HoldSameBytes(Cooked, Fresh));
	return true;
}

// A cooked image the derived data cache holds under the cook's key, dumped under the asked configuration, one byte of
// its largest compiled unit changed behind the save that hashed it: the structural gates pass it and the hash gate
// refuses it, in one line, and the cook builds it again once, storing the bytes a clean cook makes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACachedImageWithACompiledUnitByteChangedIsBuiltAgain,
	"RigLogic5.DNA3.Cook.ACachedImageWithAByteOfACompiledUnitChangedIsRefusedByTheHashGateAndBuiltAgainOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACachedImageWithACompiledUnitByteChangedIsBuiltAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	const FString Reported = FString::Printf(TEXT("the derived data cache holds is refused: it fails the structural gates or the hash gate: %hs"),
		dna3::statusName(dna3::Status::CorruptManifest));
	FStatedCook Cook(Rig);
	Cook.Reported = Reported;
	const TArray<uint8> Fresh = Cook.DumpUnder(Cook.Asked);
	const TArray<FUnitExtent> Extents = Fresh.IsEmpty() ? TArray<FUnitExtent>() : ExtentsOf(Fresh);
	int32 Largest = INDEX_NONE;
	for (int32 Index = 0; Index < Extents.Num(); ++Index)
	{
		if (IsCompiledUnitType(Extents[Index].Entry.type) && (Largest == INDEX_NONE || Extents[Index].Entry.size > Extents[Largest].Entry.size))
		{
			Largest = Index;
		}
	}
	if (!TestTrue(TEXT("the asset takes the authored image, and its dump holds a compiled unit"), Cook.bTaken && Largest != INDEX_NONE && Extents[Largest].Entry.size > 0u))
	{
		return false;
	}
	TArray<uint8> Changed(Fresh);
	Changed[static_cast<int32>(Extents[Largest].Offset + static_cast<uint64>(Extents[Largest].Entry.size) / 2u)] ^= 0x01;
	const TSharedPtr<FDNA3Image> Loaded = FDNA3ImageTestSeam::Load(TArray<uint8>(Changed)).Image;
	if (!TestTrue(TEXT("the changed image loads, passes the structural gates and fails the hash gate alone"), Loaded.IsValid()
		&& static_cast<bool>(Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::Structural))
		&& Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::Hash).status == dna3::Status::CorruptManifest))
	{
		return false;
	}
	Cook.Store(Changed);
	const TArray<uint8> Cooked = Cook.Cook();
	TestTrue(TEXT("the cached image is refused in one line naming the hash gate's verdict"), Cook.NumReported == 1);
	TestTrue(TEXT("one build, its bytes a clean cook's"), Cook.NumCookBuilds == 1 && HoldSameBytes(Cooked, Fresh));
	return true;
}

// A cooked image the derived data cache holds under the cook's key, dumped under the asked configuration, one byte
// between two of its units changed: outside every unit's hash and the manifest's, it is taken: no build, no refusal.
// A save lays the units back to back, each starting and sized at a multiple of N2IO_DEFAULT_ALIGNMENT, so the dump holds
// no such byte: the gap is opened here, N2IO_DEFAULT_ALIGNMENT zero bytes ahead of the second unit, every unit behind it
// moved by as much in the index and the manifest's hash stated anew, which the index gate takes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACachedImageWithAByteBetweenUnitsChangedIsTaken,
	"RigLogic5.DNA3.Cook.ACachedImageWithAByteOfThePaddingBetweenItsUnitsChangedIsTaken",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACachedImageWithAByteBetweenUnitsChangedIsTaken::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	FStatedCook Cook(Rig);
	Cook.Reported = TEXT("the derived data cache holds is refused");
	const TArray<uint8> Fresh = Cook.DumpUnder(Cook.Asked);
	if (!TestTrue(TEXT("the asset takes the authored image, and it is dumped"), Cook.bTaken && !Fresh.IsEmpty()))
	{
		return false;
	}
	TArray<FUnitExtent> Extents = ExtentsOf(Fresh);
	Extents.Sort([](const FUnitExtent& A, const FUnitExtent& B) { return A.Offset < B.Offset; });
	bool bBackToBack = Extents.Num() > 1;
	for (int32 Index = 1; Index < Extents.Num(); ++Index)
	{
		bBackToBack &= Extents[Index - 1].Offset + static_cast<uint64>(Extents[Index - 1].Entry.size) == Extents[Index].Offset;
	}
	if (!TestTrue(TEXT("the dump holds two units or more, back to back"), bBackToBack))
	{
		return false;
	}
	const int32 Gap = static_cast<int32>(Extents[1].Offset);
	TArray<uint8> Changed(Fresh);
	Changed.InsertZeroed(Gap, N2IO_DEFAULT_ALIGNMENT);
	const char* const Base = reinterpret_cast<const char*>(Changed.GetData());
	for (n2io::Index& Entry : *n2io::indexTableOf(reinterpret_cast<char*>(Changed.GetData())))
	{
		if (!Entry.ptr.isNull() && Entry.offset(Base) >= static_cast<n2io::AbsOffType>(Gap))
		{
			Entry.ptr.relOffset += N2IO_DEFAULT_ALIGNMENT;
		}
	}
	n2io::ImageHeader* const Header = reinterpret_cast<n2io::ImageHeader*>(Changed.GetData());
	Header->manifestHash = 0u;
	Header->manifestHash = n2io::fnv1a64qword(Base, static_cast<std::size_t>(n2io::impl::manifestEnd(Base)));
	Changed[Gap] ^= 0x01;
	const TSharedPtr<FDNA3Image> Loaded = FDNA3ImageTestSeam::Load(TArray<uint8>(Changed)).Image;
	if (!TestTrue(TEXT("the image with the gap, a byte of it changed, loads and passes the structural gates and the hash gate"), Loaded.IsValid()
		&& static_cast<bool>(Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::Structural))
		&& static_cast<bool>(Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::Hash))))
	{
		return false;
	}
	Cook.Store(Changed);
	const TArray<uint8> Cooked = Cook.Cook();
	TestTrue(TEXT("no build and no refusal: the cached image is taken"), Cook.NumCookBuilds == 0 && Cook.NumReported == 0 && !Cooked.IsEmpty());
	return true;
}

// A cook in Float whose own dump is in half floats, which the Restore check under its configuration passes with its
// modules widened, is never built again: one build, the refusal in the cook's one Warning, and the asset's own image
// stored in place of a cooked one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookABuiltImageTheRestoreCheckRefusesIsNotBuiltAgain,
	"RigLogic5.DNA3.Cook.ABuiltImageTheRestoreCheckRefusesIsReportedOnceAndNotBuiltAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookABuiltImageTheRestoreCheckRefusesIsNotBuiltAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	FStatedCook Cook(Rig);
	const TArray<uint8> Built = Cook.DumpUnder(Cook.Other);
	const TOptional<rl5::Result> BuiltRestore = Cook.CheckUnderAsked(Built, rl5::CompiledUnitCheck::Restore);
	if (!TestTrue(TEXT("the asset takes the authored image, the dumps under the two storage types differ, and the Restore check passes the half float one adapted"),
		Cook.bTaken && Built != Cook.DumpUnder(Cook.Asked) && BuiltRestore.IsSet() && BuiltRestore->status == rl5::Status::Ok && BuiltRestore->data > 0u))
	{
		return false;
	}
	Cook.Reported = AdaptedRefusalOf(BuiltRestore.GetValue());
	Cook.Extension.Dumped = Cook.Other;
	AddExpectedMessagePlain(TEXT("no compiled unit is cooked: the cooked image is refused: ") + Cook.Reported, ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	const TArray<uint8> Cooked = Cook.Cook();
	TestTrue(TEXT("one build, reported in one line, and the asset's own image stored"), Cook.NumCookBuilds == 1 && Cook.NumReported == 1 && HoldSameBytes(Cooked, Rig.Image->GetBytes()));
	return true;
}

// The first cook of a mesh's DNA3 user data builds its record and puts it in the derived data cache; a second cook of the
// unchanged mesh and asset, its prepared record released between, takes it from there: no build, the same bytes, the
// mesh's record. Each cook reads the mesh data inputs once, the miss and the hit alike.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookASecondCookOfAMeshBuildsNoRecord,
	"RigLogic5.DNA3.Cook.ASecondCookOfAnUnchangedMeshAndAssetBuildsNoNamesRecord",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookASecondCookOfAMeshBuildsNoRecord::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	FMeshDataCook Cook(TEXT("the cooked mesh data the derived data cache holds is refused"));
	if (!TestTrue(TEXT("the mesh carries an asset of the authored rig"), Cook.Fixture.BuildMesh(*this, true, 2u) && Cook.Take()))
	{
		return false;
	}
	const TOptional<TArray<uint8>> First = Cook.Cook();
	const int32 ReadsAtTheMiss = Cook.NumMeshDataReads;
	const TOptional<TArray<uint8>> Second = Cook.Cook();
	TestTrue(TEXT("one build and no refusal across two cooks, both saves the same record"),
		Cook.Extension.NumMeshDataBuilds == 1 && Cook.NumReported == 0 && First.IsSet() && Second.IsSet() && !First->IsEmpty() && HoldSameBytes(*First, *Second));
	TestTrue(*FString::Printf(TEXT("the inputs are read once on the miss (%d) and once on the hit (%d)"), ReadsAtTheMiss, Cook.NumMeshDataReads - ReadsAtTheMiss),
		ReadsAtTheMiss == 1 && Cook.NumMeshDataReads == 2);
	TestTrue(TEXT("the record the cache held is the mesh's under the key a game takes, mapping it as Resolve does"),
		Second.IsSet() && ParsedNamesRecordOf(*Second, *Cook.Fixture.Asset, *Cook.Fixture.Mesh).IsValid());
	return true;
}

// The key of a mesh's record names its inputs in order, and each changed alone gives a key of its own; a cook behind each
// change the tests can make builds again - a renamed bone, a renamed morph target, the extension's part of the key
// changed as a step of the code would change it, the asset's rig re-imported with a joint renamed - and a cook behind a
// rotated reference pose, no name changed, builds none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookEachInputOfTheMeshDataKeyBuildsAgain,
	"RigLogic5.DNA3.Cook.EachInputOfTheNamesRecordsKeyBuildsAgainAndARotatedReferencePoseDoesNot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookEachInputOfTheMeshDataKeyBuildsAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	FMeshDataCook Cook(TEXT("the cooked mesh data the derived data cache holds is refused"));
	const FAuthoredRig Renamed = AuthorRig(*this, 2u, [](dna3::Fragment& Fragment)
	{
		SetText(Fragment.joints(0u).names()[1], TEXT("renamed_joint"));
	});
	if (!TestTrue(TEXT("the mesh carries an asset of the authored rig, and the rig authors with a joint renamed"),
		Cook.Fixture.BuildMesh(*this, true, 2u) && Cook.Take() && Renamed.Image.IsValid()))
	{
		return false;
	}
	USkeletalMesh& Mesh = *Cook.Fixture.Mesh;
	const TUniquePtr<const IDNA3MeshDataInputs> Inputs = Cook.Extension.Standing.ReadMeshDataInputs(Mesh, *Cook.Fixture.Asset);
	const FString Text = Inputs.IsValid() ? Cook.Extension.Standing.GetMeshDataCookKey(*Inputs) : FString();
	TArray<FString> Fields;
	Text.ParseIntoArray(Fields, TEXT(" "));
	const TArray<FString> Names = {TEXT("N2IO"), TEXT("DNA3"), TEXT("Form"), TEXT("Rules"), TEXT("Rig"), TEXT("LODs"), TEXT("Mesh")};
	bool bNamed = Fields.Num() == Names.Num();
	TSet<FString> Keys = {FDNA3AssetTestSeam::GetCookKey({TEXT("MeshData=") + Text})};
	for (int32 Field = 0; bNamed && Field < Fields.Num(); ++Field)
	{
		bNamed = Fields[Field].StartsWith(Names[Field] + TEXT("="), ESearchCase::CaseSensitive);
		TArray<FString> Changed = Fields;
		Changed[Field] += TEXT("changed");
		Keys.Add(FDNA3AssetTestSeam::GetCookKey({TEXT("MeshData=") + FString::Join(Changed, TEXT(" "))}));
	}
	TestTrue(*FString::Printf(TEXT("the key's inputs are N2IO, DNA3, Form, Rules, Rig, LODs, Mesh, in that order: %s"), *Text), bNamed);
	TestTrue(TEXT("each input changed alone gives a key of its own"), Keys.Num() == Fields.Num() + 1);
	const auto BuildsBehindACook = [&Cook]()
	{
		const TOptional<TArray<uint8>> Record = Cook.Cook();
		return Record.IsSet() && !Record->IsEmpty() ? Cook.Extension.NumMeshDataBuilds : INDEX_NONE;
	};
	const int32 AtTheFirstCook = BuildsBehindACook();
	const int32 NumBones = Mesh.GetRefSkeleton().GetNum();
	{
		FReferenceSkeletonModifier Modifier(Mesh.GetRefSkeleton(), Cook.Fixture.Skeleton.Get());
		Modifier.UpdateRefPoseTransform(NumBones - 1, FTransform(FQuat(FVector::ZAxisVector, 0.5)));
	}
	const int32 BehindTheRotatedPose = BuildsBehindACook();
	{
		FReferenceSkeletonModifier Modifier(Mesh.GetRefSkeleton(), Cook.Fixture.Skeleton.Get());
		Modifier.Rename(Mesh.GetRefSkeleton().GetBoneName(NumBones - 1), FName(TEXT("renamed_bone")));
	}
	const int32 BehindTheRenamedBone = BuildsBehindACook();
	TArray<FName> MorphTargetNames(Mesh.GetMorphTargetNames());
	if (!TestTrue(TEXT("the mesh has morph targets"), MorphTargetNames.Num() > 0))
	{
		return false;
	}
	MorphTargetNames[0] = FName(TEXT("renamed__morph_target"));
	Mesh.SetMorphTargetNames(MoveTemp(MorphTargetNames));
	const int32 BehindTheRenamedMorphTarget = BuildsBehindACook();
	Cook.Extension.MeshDataKey += TEXT("stepped");
	const int32 BehindTheSteppedCode = BuildsBehindACook();
	const bool bTaken = Cook.Fixture.Asset->Import(Renamed.Image.ToSharedRef());
	const int32 BehindTheRenamedJoint = BuildsBehindACook();
	TestTrue(*FString::Printf(TEXT("builds: %d at the first cook, %d behind the rotated pose, %d behind the renamed bone, %d behind the renamed morph target, %d behind the stepped code, %d behind the renamed joint"),
		AtTheFirstCook, BehindTheRotatedPose, BehindTheRenamedBone, BehindTheRenamedMorphTarget, BehindTheSteppedCode, BehindTheRenamedJoint),
		AtTheFirstCook == 1 && BehindTheRotatedPose == 1 && BehindTheRenamedBone == 2 && BehindTheRenamedMorphTarget == 3 && BehindTheSteppedCode == 4 && bTaken
		&& BehindTheRenamedJoint == 5);
	TestTrue(TEXT("no cached record is refused"), Cook.NumReported == 0);
	return true;
}

// A composed character's mesh cooked under one composition and then under a second composition of the same assets builds
// its record under each, each the mesh's under its own composition.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookAnotherCompositionBuildsTheRecordAgain,
	"RigLogic5.DNA3.Cook.AComposedCharactersMeshCookedUnderAnotherCompositionBuildsItsNamesRecordAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookAnotherCompositionBuildsTheRecordAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const n2io::UnitId SecondMemberLODs[FComposedRig::NumLODs] = {0u, 3u};
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, FComposedRig::MemberUnit, FComposedRig::MemberLODs, nullptr, SecondMemberLODs);
	FMeshDataCook Cook(TEXT("the cooked mesh data the derived data cache holds is refused"));
	const TCHAR* const Prefixes[] = {TEXT(""), TEXT("body_")};
	Cook.Fixture.BuildSkeletalMesh(Prefixes);
	if (!TestTrue(TEXT("the mesh carries an asset of the composed character under its first composition"),
		Whole.Image.IsValid() && Cook.Fixture.BuildAsset(*this, Whole.Image, Whole.Composition, true) && Cook.Take()))
	{
		return false;
	}
	const TOptional<TArray<uint8>> UnderTheFirst = Cook.Cook();
	const bool bFirstParses = UnderTheFirst.IsSet() && ParsedNamesRecordOf(*UnderTheFirst, *Cook.Fixture.Asset, *Cook.Fixture.Mesh).IsValid();
	const bool bTaken = Cook.Fixture.Asset->Import(Whole.Image.ToSharedRef(), Whole.SecondComposition);
	const TOptional<TArray<uint8>> UnderTheSecond = Cook.Cook();
	TestTrue(*FString::Printf(TEXT("a build under each composition (%d), each record the mesh's under its own"), Cook.Extension.NumMeshDataBuilds),
		bFirstParses && bTaken && Cook.Extension.NumMeshDataBuilds == 2 && UnderTheSecond.IsSet()
		&& ParsedNamesRecordOf(*UnderTheSecond, *Cook.Fixture.Asset, *Cook.Fixture.Mesh).IsValid());
	return true;
}

// A record the derived data cache holds under the cook's key that the check refuses - one keyed to another mesh's names,
// one cut short - is no hit: it is reported in one Log line and built again once, the save carries the built record, and the
// next cook takes the value put in its place; each cook reads the mesh data inputs once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookACachedRecordTheCheckRefusesIsBuiltAgain,
	"RigLogic5.DNA3.Cook.ACachedNamesRecordThatFailsItsCheckIsBuiltAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookACachedRecordTheCheckRefusesIsBuiltAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	struct FRefusedRecord
	{
		const TCHAR* What;
		TArray<uint8> Bytes;
	};
	FMeshDataCook Cook(TEXT("the cooked mesh data the derived data cache holds is refused: "));
	if (!TestTrue(TEXT("the mesh carries an asset of the authored rig"), Cook.Fixture.BuildMesh(*this, true, 2u) && Cook.Take()))
	{
		return false;
	}
	const TUniquePtr<const IDNA3MeshDataInputs> Inputs = Cook.Extension.Standing.ReadMeshDataInputs(*Cook.Fixture.Mesh, *Cook.Fixture.Asset);
	const TArray<uint8> Fresh = Inputs.IsValid() ? Cook.Extension.Standing.CookMeshData(*Inputs) : TArray<uint8>();
	// The mesh's key: the eight bytes behind the form and the rig's key.
	const int32 MeshKeyAt = 1 + static_cast<int32>(sizeof(uint64));
	if (!TestTrue(TEXT("the standing extension builds the mesh's record"), Fresh.Num() > MeshKeyAt))
	{
		return false;
	}
	FRefusedRecord Refused[] = {{TEXT("a record keyed to another mesh's names"), Fresh}, {TEXT("a record cut short"), TArray<uint8>(Fresh.GetData(), Fresh.Num() - 1)}};
	Refused[0].Bytes[MeshKeyAt] = static_cast<uint8>(~Refused[0].Bytes[MeshKeyAt]);
	for (const FRefusedRecord& Each : Refused)
	{
		Cook.Extension.MeshDataKey = FGuid::NewGuid().ToString();
		const int32 BuildsBefore = Cook.Extension.NumMeshDataBuilds;
		const int32 ReportedBefore = Cook.NumReported;
		const int32 ReadsBefore = Cook.NumMeshDataReads;
		Cook.Store(Each.Bytes);
		const TOptional<TArray<uint8>> Rebuilt = Cook.Cook();
		const int32 AtTheRebuild = Cook.Extension.NumMeshDataBuilds;
		const int32 ReportedAtTheRebuild = Cook.NumReported;
		const int32 ReadsAtTheRebuild = Cook.NumMeshDataReads;
		const TOptional<TArray<uint8>> Taken = Cook.Cook();
		TestTrue(*FString::Printf(TEXT("%s: reported in one line and built again once, the save carrying the built record, the next cook taking the value put in its place"), Each.What),
			ReportedAtTheRebuild == ReportedBefore + 1 && AtTheRebuild == BuildsBefore + 1 && Cook.Extension.NumMeshDataBuilds == AtTheRebuild && Cook.NumReported == ReportedAtTheRebuild
			&& Rebuilt.IsSet() && Taken.IsSet() && HoldSameBytes(*Rebuilt, Fresh) && HoldSameBytes(*Taken, Fresh));
		TestTrue(*FString::Printf(TEXT("%s: the inputs are read once by the cook that refuses the cached record and builds again, and once by the next"), Each.What),
			ReadsAtTheRebuild == ReadsBefore + 1 && Cook.NumMeshDataReads == ReadsBefore + 2);
	}
	return true;
}

// A record built that the check refuses (the extension hands back the record cut short) is neither put nor written: one
// Warning, the save writes no record, and the derived data cache holds nothing under the cook's key.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookABuiltRecordTheCheckRefusesIsNeitherPutNorWritten,
	"RigLogic5.DNA3.Cook.ABuiltNamesRecordThatFailsItsCheckIsNeitherPutNorWritten",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookABuiltRecordTheCheckRefusesIsNeitherPutNorWritten::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	FMeshDataCook Cook(TEXT("no cooked mesh data is written for "));
	if (!TestTrue(TEXT("the mesh carries an asset of the authored rig"), Cook.Fixture.BuildMesh(*this, true, 2u) && Cook.Take()))
	{
		return false;
	}
	Cook.Extension.bTruncatesMeshData = true;
	AddExpectedMessagePlain(TEXT("no cooked mesh data is written for "), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	const TOptional<TArray<uint8>> Record = Cook.Cook();
	TestTrue(TEXT("one build, reported in one Warning, the save writing no record, read whole, and nothing held under the key"),
		Cook.Extension.NumMeshDataBuilds == 1 && Cook.NumReported == 1 && Record.IsSet() && Record->IsEmpty() && !Cook.IsHeld());
	return true;
}

// Two targets' PreSaves back to back, with no wait between, make one record: one build and one check, the second target
// asking no cache, and both targets' saves write the same record.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTwoTargetsBackToBackMakeOneRecord,
	"RigLogic5.DNA3.Cook.TwoTargetsPreSavedBackToBackMakeOneNamesRecord",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTwoTargetsBackToBackMakeOneRecord::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	const TArray<ITargetPlatform*>& Platforms = GetTargetPlatformManagerRef().GetTargetPlatforms();
	if (Platforms.Num() < 2)
	{
		AddWarning(TEXT("skipped: the editor knows fewer than two target platforms"));
		return true;
	}
	FMeshDataCook Cook(TEXT("the cooked mesh data the derived data cache holds is refused"));
	if (!TestTrue(TEXT("the mesh carries an asset of the authored rig"), Cook.Fixture.BuildMesh(*this, true, 2u) && Cook.Take()))
	{
		return false;
	}
	{
		const FRegisteredImageExtension Registered(&Cook.Extension);
		PreSaveForCook(*Cook.UserData, Platforms[0]);
		PreSaveForCook(*Cook.UserData, Platforms[1]);
	}
	const TOptional<TArray<uint8>> First = Cook.Saved(Platforms[0]);
	const TOptional<TArray<uint8>> Second = Cook.Saved(Platforms[1]);
	UE::DerivedData::GetCache().WaitForIdle();
	TestTrue(TEXT("one build and one check across the two targets, both saves the same record"),
		Cook.Extension.NumMeshDataBuilds == 1 && Cook.Extension.NumMeshDataGates == 1 && First.IsSet() && Second.IsSet() && !First->IsEmpty() && HoldSameBytes(*First, *Second));
	return true;
}

// The key of a mesh's record begins with the code it is made by - the revisions of N2IO and DNA3, the record's form and
// the version of its rules - and the record's cook dependency hashes that text and nothing else: the two name the same
// facts.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3CookTheMeshDataKeyAndItsDependencyNameTheSameCode,
	"RigLogic5.DNA3.Cook.TheNamesRecordsKeyAndItsCookDependencyNameTheSameCode",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3CookTheMeshDataKeyAndItsDependencyNameTheSameCode::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::StreamedAssetTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	const FRL5ImageExtension Extension;
	const TUniquePtr<const IDNA3MeshDataInputs> Inputs = Extension.ReadMeshDataInputs(*Fixture.Mesh, *Fixture.Asset);
	const FString Text = Inputs.IsValid() ? Extension.GetMeshDataCookKey(*Inputs) : FString();
	const int32 RigAt = Text.Find(TEXT(" Rig="), ESearchCase::CaseSensitive);
	const FString Code = RigAt != INDEX_NONE ? Text.Left(RigAt) : FString();
	FBlake3 Hasher;
	bool bError = false;
	UE::Cook::FCookDependencyContext Context(&Hasher, [&bError](ELogVerbosity::Type, FString&&, bool bInvalidated)
	{
		bError |= bInvalidated;
	}, NAME_None);
	FRL5ImageExtension::HashMeshDataCookDependency(FCbFieldViewIterator(), Context);
	const FBlake3Hash OfTheDependency = Hasher.Finalize();
	TestEqual(TEXT("the key begins with the code: the revisions of N2IO and DNA3, the record's form and the version of its rules"), Code,
		FString::Printf(TEXT("N2IO=%hs DNA3=%hs Form=%d Rules=%d"), DNA3LIB_N2IO_REVISION, DNA3LIB_DNA3_REVISION, static_cast<int32>(FRL5MeshNames::CookedForm), static_cast<int32>(FRL5MeshNames::CookedRules)));
	TestTrue(TEXT("the dependency hashes that text and nothing else"), !bError && OfTheDependency == FBlake3::HashBuffer(*Code, static_cast<uint64>(Code.Len()) * sizeof(TCHAR)));
	return true;
}

#endif
