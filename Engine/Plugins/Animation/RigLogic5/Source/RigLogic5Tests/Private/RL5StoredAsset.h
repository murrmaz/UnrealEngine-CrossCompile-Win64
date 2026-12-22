// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetCustomVersion.h"
#include "DNA3Image.h"
#include "DNA3ImageBulkData.h"
#include "RL5AuthoredRig.h"

#include "CoreMinimal.h"
#include "AssetRegistry/AssetData.h"
#include "Containers/ArrayView.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Serialization/CustomVersion.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "Templates/Function.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Linker.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"

#include <dna3/Types.h>
#include <n2io/Manifest.h>
#include <n2io/PersistentId.h>

#include <initializer_list>

namespace UE::RL5Module::Tests
{
	// Overwrites the image's first word: bytes the load gates refuse as InvalidHeader.
	inline void BreakTheHeader(TArrayView<uint8> Stored)
	{
		FMemory::Memset(Stored.GetData(), 0xFF, 8);
	}

	// The offset of the first 8-byte word of Image, past its header, that overwritten with ones leaves bytes
	// the load gates take and the unit layout gate refuses as CorruptUnit: what a unit laid out under another
	// declaration is to this build. INDEX_NONE, with an error added, when no word does. First and End (INDEX_NONE: the
	// image's end) bound the words tried, a unit's extent.
	inline int32 FindUnitLayoutBreakingWord(FAutomationTestBase& Test, const FDNA3Image& Image, int32 First = static_cast<int32>(sizeof(n2io::ImageHeader)), int32 End = INDEX_NONE)
	{
		const TConstArrayView<uint8> Bytes = Image.GetBytes();
		const int32 Last = End != INDEX_NONE ? FMath::Min(End, Bytes.Num()) : Bytes.Num();
		for (int32 Offset = First; Offset + 8 <= Last; Offset += 8)
		{
			TArray<uint8> Broken(Bytes);
			FMemory::Memset(Broken.GetData() + Offset, 0xFF, 8);
			const TSharedPtr<FDNA3Image> Loaded = FDNA3ImageTestSeam::Load(MoveTemp(Broken)).Image;
			if (Loaded.IsValid() && Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout).status == dna3::Status::CorruptUnit)
			{
				return Offset;
			}
		}
		Test.AddError(TEXT("no overwritten word leaves an image the load gates take and the unit layout gate refuses"));
		return INDEX_NONE;
	}

	// The offset at which Holder holds ImageBytes as they are; INDEX_NONE where it does not.
	inline int32 FindImageBytes(TConstArrayView<uint8> Holder, TConstArrayView<uint8> ImageBytes)
	{
		for (int32 Offset = 0; Offset + ImageBytes.Num() <= Holder.Num(); ++Offset)
		{
			if (FMemory::Memcmp(Holder.GetData() + Offset, ImageBytes.GetData(), ImageBytes.Num()) == 0)
			{
				return Offset;
			}
		}
		return INDEX_NONE;
	}

	// The parts of ImageBytes' stored layout, the payload of each LOD at that LOD and the inline data last, with Patch's change of the image's bytes; none
	// where ImageBytes are no image a stored layout is made of. The stored layout is the unchanged image's: a patch that breaks
	// the image changes the parts' bytes, never their ranges.
	inline TArray<TArray<uint8>> StoredPartsOf(TConstArrayView<uint8> ImageBytes, TFunctionRef<void(TArrayView<uint8>)> Patch)
	{
		const TSharedPtr<FDNA3Image> Image = FDNA3ImageTestSeam::Load(TArray<uint8>(ImageBytes)).Image;
		const TSharedPtr<FDNA3ImageBulkData> StoredLayout = Image.IsValid() ? FDNA3ImageBulkData::Create(*Image) : nullptr;
		TArray<TArray<uint8>> Parts;
		if (!StoredLayout.IsValid())
		{
			return Parts;
		}
		for (int32 Payload = 0; Payload < StoredLayout->GetNumPayloads(); ++Payload)
		{
			Parts.AddDefaulted_GetRef().SetNumZeroed(static_cast<int32>(StoredLayout->GetPayload(Payload).GetBulkDataSize()));
		}
		Parts.Add(TArray<uint8>(StoredLayout->GetInlineData()));
		TArray<uint8> Patched(ImageBytes);
		Patch(Patched);
		const TConstArrayView<FDNA3StoredRange> Ranges = StoredLayout->GetRanges();
		for (int32 Index = 0; Index < Ranges.Num(); ++Index)
		{
			const FDNA3StoredRange& Range = Ranges[Index];
			const uint64 End = Index + 1 < Ranges.Num() ? Ranges[Index + 1].ImageOffset : static_cast<uint64>(ImageBytes.Num());
			TArray<uint8>& Part = Range.Payload == INDEX_NONE ? Parts.Last() : Parts[Range.Payload];
			FMemory::Memcpy(Part.GetData() + Range.PayloadOffset, Patched.GetData() + Range.ImageOffset, End - Range.ImageOffset);
		}
		return Parts;
	}

	// Where Holder holds each of Parts; INDEX_NONE for one it does not.
	inline TArray<int32> FindStoredParts(TConstArrayView<uint8> Holder, const TArray<TArray<uint8>>& Parts)
	{
		TArray<int32> At;
		for (const TArray<uint8>& Part : Parts)
		{
			At.Add(FindImageBytes(Holder, Part));
		}
		return At;
	}

	// Whether Holder holds the stored layout of ImageBytes, changed by Patch.
	inline bool HoldsStoredLayout(TConstArrayView<uint8> Holder, TConstArrayView<uint8> ImageBytes, TFunctionRef<void(TArrayView<uint8>)> Patch)
	{
		const TArray<TArray<uint8>> Parts = StoredPartsOf(ImageBytes, Patch);
		return !Parts.IsEmpty() && !FindStoredParts(Holder, Parts).Contains(INDEX_NONE);
	}

	// Holder holds the stored layout of ImageBytes, the inline data and each payload as they are: Patch changes the image's
	// bytes and Holder takes the change part by part, so it holds the stored layout of the changed image. False,
	// Holder as it was, where ImageBytes are no image a stored layout is made of or Holder lacks a part of the stored layout.
	inline bool PatchStoredLayout(TArray<uint8>& Holder, TConstArrayView<uint8> ImageBytes, TFunctionRef<void(TArrayView<uint8>)> Patch)
	{
		const TArray<int32> At = FindStoredParts(Holder, StoredPartsOf(ImageBytes, [](TArrayView<uint8>) {}));
		if (At.IsEmpty() || At.Contains(INDEX_NONE))
		{
			return false;
		}
		const TArray<TArray<uint8>> Patched = StoredPartsOf(ImageBytes, Patch);
		for (int32 Part = 0; Part < Patched.Num(); ++Part)
		{
			FMemory::Memcpy(Holder.GetData() + At[Part], Patched[Part].GetData(), Patched[Part].Num());
		}
		return true;
	}

	// Whether the image Asset hands out holds the fragment 0 of each of AssetIds, in their order, and no other.
	inline bool Describes(const UDNA3Asset& Asset, std::initializer_list<uint32> AssetIds)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset.GetImage();
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedImage = Image.IsValid() ? Image->TryLock() : FDNA3ImageLock<UE::DNA3Module::FFixedResidency>();
		if (!Image.IsValid() || LockedImage->GetDNA().fragments().size() != AssetIds.size())
		{
			return false;
		}
		bool bDescribes = true;
		std::size_t Index = 0;
		for (const uint32 AssetId : AssetIds)
		{
			const dna3::Fragment* Fragment = LockedImage->GetDNA().fragments()[Index];
			bDescribes = bDescribes && static_cast<uint32>(Fragment->assetId()) == AssetId && static_cast<uint32>(Fragment->fragmentId()) == 0u;
			++Index;
		}
		return bDescribes;
	}

	// The value of the asset registry tag Name Asset writes; empty where it writes none.
	inline FString RegistryTag(const UDNA3Asset& Asset, const TCHAR* Name)
	{
		FString Value;
		FAssetData(&Asset).GetTagValue(FName(Name), Value);
		return Value;
	}

	// The six tags of what an asset's image holds, by name, as Asset writes them.
	inline FString ImageTagsOf(const UDNA3Asset& Asset)
	{
		const TCHAR* const Names[] = {TEXT("DatabaseId"), TEXT("DatabaseName"), TEXT("AssetId"), TEXT("AssetName"), TEXT("NumLODs"), TEXT("NumFragments")};
		TArray<FString> Values;
		for (const TCHAR* Name : Names)
		{
			Values.Add(FString::Printf(TEXT("%s=%s"), Name, *RegistryTag(Asset, Name)));
		}
		return FString::Join(Values, TEXT(", "));
	}

	// Object's state as a save writes it.
	inline TArray<uint8> SerializedState(UObject& Object)
	{
		TArray<uint8> State;
		FMemoryWriter Writer(State, true);
		FObjectAndNameAsStringProxyArchive Saving(Writer, false);
		Object.Serialize(Saving);
		return State;
	}

	// Object takes Saved as a load gives an object its state, from a package that names the running build's custom
	// versions, the asset's stamped Stamp, and has no linker, as the cooked loader reads an export: a cooked package where
	// bCooked, as a cook's save wrote Saved, which reads no stamp. Whether the load read Saved to its end and left its
	// archive in no error.
	inline bool LoadInto(UObject& Object, TArray<uint8>& Saved, bool bCooked, int32 Stamp = FDNA3AssetCustomVersion::LatestVersion)
	{
		FMemoryReader Reader(Saved, true);
		FCustomVersionContainer Versions = FCurrentCustomVersions::GetAll();
		Versions.SetVersion(FDNA3AssetCustomVersion::GUID, Stamp, TEXT("DNA3AssetVersion"));
		Reader.SetCustomVersions(Versions);
		Reader.SetIsLoadingFromCookedPackage(bCooked);
		FObjectAndNameAsStringProxyArchive Loading(Reader, false);
		Object.Serialize(Loading);
		return !Loading.IsError() && !Reader.IsError() && Reader.Tell() == Reader.TotalSize();
	}

	// A transient asset that takes Saved as LoadInto gives it; a cooked package's layout is the number in its own bytes.
	inline UDNA3Asset* LoadFrom(TArray<uint8>& Saved, bool bCooked, int32 Stamp = FDNA3AssetCustomVersion::LatestVersion)
	{
		UDNA3Asset* Loaded = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		LoadInto(*Loaded, Saved, bCooked, Stamp);
		return Loaded;
	}

	// An asset as a later session finds it: saved under the project's Saved directory while its image passed every gate,
	// dropped and loaded back; BeforeSave and PatchStoredImage make it hold what no import of this build stores. The file
	// is removed with the object.
	struct FStoredAsset
	{
		FStoredAsset() = default;
		FStoredAsset(const FStoredAsset&) = delete;
		FStoredAsset& operator=(const FStoredAsset&) = delete;

		~FStoredAsset()
		{
			if (Asset != nullptr)
			{
				Asset->ClearFlags(RF_Public | RF_Standalone);
				Asset->MarkAsGarbage();
			}
			// The loaded package's loader holds the file open.
			if (Package != nullptr)
			{
				ResetLoaders(Package);
			}
			if (!Filename.IsEmpty() && !IFileManager::Get().Delete(*Filename, false, false, true) && Test != nullptr)
			{
				Test->AddError(FString::Printf(TEXT("the stored asset's file is left behind: %s"), *Filename));
			}
		}

		bool Store(FAutomationTestBase& InTest, const TCHAR* Name, TConstArrayView<uint8> ImageBytes,
			TFunctionRef<void(UDNA3Asset&)> BeforeSave, TFunctionRef<void(TArrayView<uint8>)> PatchStoredImage, n2io::PersistentId Composition = n2io::PersistentId())
		{
			Test = &InTest;
			const FString PackageName = FString(TEXT("/Temp/RigLogic5Tests/")) + Name;
			Filename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
			if (!Save(InTest, PackageName, Name, ImageBytes, BeforeSave, PatchStoredImage, Composition))
			{
				return false;
			}
			Package = LoadPackage(nullptr, *PackageName, LOAD_None);
			Asset = Package != nullptr ? FindObject<UDNA3Asset>(Package, Name) : nullptr;
			return InTest.TestNotNull(TEXT("the package loads back with its asset"), Asset);
		}

		// The first half of Store, for a package of any name: the asset saved, out of memory, its file patched
		// and left where the package's name puts it.
		static bool Save(FAutomationTestBase& InTest, const FString& PackageName, const TCHAR* Name, TConstArrayView<uint8> ImageBytes,
			TFunctionRef<void(UDNA3Asset&)> BeforeSave, TFunctionRef<void(TArrayView<uint8>)> PatchStoredImage, n2io::PersistentId Composition)
		{
			const FString SavedFilename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
			IFileManager::Get().Delete(*SavedFilename, false, false, true);

			TWeakObjectPtr<UDNA3Asset> InMemory;
			{
				const TSharedPtr<FDNA3Image> Image = ImportImage(InTest, TArray<uint8>(ImageBytes));
				UPackage* Saved = CreatePackage(*PackageName);
				UDNA3Asset* ToSave = NewObject<UDNA3Asset>(Saved, Name, RF_Public | RF_Standalone);
				InMemory = ToSave;
				bool bSaved = false;
				if (Image.IsValid() && ToSave->Import(Image.ToSharedRef(), Composition))
				{
					BeforeSave(*ToSave);
					FSavePackageArgs Arguments;
					Arguments.TopLevelFlags = RF_Public | RF_Standalone;
					bSaved = UPackage::SavePackage(Saved, ToSave, *SavedFilename, Arguments);
				}
				// The asset in memory gives way to the file.
				ToSave->ClearFlags(RF_Public | RF_Standalone);
				if (!InTest.TestTrue(TEXT("the asset takes the image and its package saves"), bSaved))
				{
					return false;
				}
			}
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			if (!InTest.TestFalse(TEXT("the saved asset is out of memory before the load"), InMemory.IsValid()))
			{
				return false;
			}

			TArray<uint8> File;
			if (!InTest.TestTrue(TEXT("the saved file reads"), FFileHelper::LoadFileToArray(File, *SavedFilename)))
			{
				return false;
			}
			if (!InTest.TestTrue(TEXT("the saved file holds the image's stored layout, its parts as they are"), PatchStoredLayout(File, ImageBytes, PatchStoredImage)))
			{
				return false;
			}
			return InTest.TestTrue(TEXT("the saved file is written back"), FFileHelper::SaveArrayToFile(File, *SavedFilename));
		}

		UDNA3Asset* Asset = nullptr;

	private:
		FAutomationTestBase* Test = nullptr;
		UPackage* Package = nullptr;
		FString Filename;
	};

	// Target takes Source's stored state through Serialize, as a reload does under its readers, the image's bytes changed
	// by PatchStoredImage; Target may be Source. A property at its default is not written. False, an error added and
	// Target as it was, where Source hands out no image or its state does not hold the image's bytes as they are.
	inline bool LoadInPlace(FAutomationTestBase& Test, UDNA3Asset& Target, UDNA3Asset& Source, TFunctionRef<void(TArrayView<uint8>)> PatchStoredImage)
	{
		TArray<uint8> State = SerializedState(Source);
		const TSharedPtr<const FDNA3Image> Image = Source.GetImage();
		if (!Test.TestTrue(TEXT("the asset's serialized state holds the stored layout of the image it hands out, its parts as they are"),
			Image.IsValid() && PatchStoredLayout(State, Image->GetBytes(), PatchStoredImage)))
		{
			return false;
		}
		FMemoryReader Reader(State, true);
		FObjectAndNameAsStringProxyArchive Loading(Reader, false);
		Target.Serialize(Loading);
		return true;
	}
}

#endif
